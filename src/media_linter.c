#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <glib.h>
#include <libavformat/avformat.h>

#include "linter.h"
#include "media_linter.h"
#include "report.h"

// https://en.wikipedia.org/wiki/Binary_prefix#Definitions
static const int MEBIBIT = 1048576;

// The minimum bit rate for a video that we're willing to tolerate.
static const int MIN_BIT_RATE = 2 * 1048576;

// The minimum frame size for a video that we're willing to tolerate.
static const int MIN_PIXEL_COUNT = 1280 * 720;

// Accumulated cross-stream facts collected during probe_streams().
typedef struct
{
    // Audio
    int audio_count;
    unsigned int first_audio_idx;
    const char *first_audio_lang; // NULL = no audio; points into AVStream metadata

    // Subtitles
    int subtitle_count;
    int pgs_subtitle_count;
    bool has_english_subtitle;

    // Any track (audio or subtitle)
    bool has_english_audio;
    const char *first_foreign_lang; // first known non-English language tag; NULL if none
} MediaSummary;

static const char *stream_language(AVStream *stream)
{
    AVDictionaryEntry *lang = av_dict_get(stream->metadata, "language", NULL, 0);
    return lang ? lang->value : NULL;
}

static bool is_english(const char *lang)
{
    return lang && (strcmp(lang, "eng") == 0 || strcmp(lang, "en") == 0);
}

// A language tag that actually identifies a language (i.e. not missing or "und").
static bool is_known_language(const char *lang)
{
    return lang && lang[0] != '\0' && strcmp(lang, "und") != 0;
}

// Record a track's language for the cross-stream English presence check.
static void note_language(MediaSummary *summary, const char *lang)
{
    if (is_known_language(lang) && !is_english(lang) && summary->first_foreign_lang == NULL)
    {
        summary->first_foreign_lang = lang;
    }
}

// Single pass over all streams. Video lints fire immediately (no cross-stream
// dependencies). Audio and subtitle facts are accumulated for post-loop lints.
static void probe_streams(AVFormatContext *ctx, MediaSummary *summary, const char *path, LinterState *state)
{
    for (unsigned int i = 0; i < ctx->nb_streams; i++)
    {
        AVStream *stream = ctx->streams[i];
        AVCodecParameters *codecpar = stream->codecpar;

        if (codecpar->codec_type == AVMEDIA_TYPE_VIDEO && stream->disposition != AV_DISPOSITION_ATTACHED_PIC)
        {
            // Check video bit rate, ignoring streams where it could not be determined.
            if (codecpar->bit_rate != 0 && codecpar->bit_rate <= MIN_BIT_RATE)
            {
                char msg[128] = {0};
                snprintf(msg, sizeof(msg), "%.2f Mibps [track %d].", codecpar->bit_rate / (float)MEBIBIT, i);
                reporting_context_add(state->reporting_context, path, CLASS_VIDEO_BITRATE, msg);
            }

            // Check video resolution.
            int pixel_count = codecpar->width * codecpar->height;
            if (pixel_count <= MIN_PIXEL_COUNT)
            {
                char msg[128] = {0};
                snprintf(msg, sizeof(msg), "%dx%d [track %d].", codecpar->width, codecpar->height, i);
                reporting_context_add(state->reporting_context, path, CLASS_VIDEO_RESOLUTION, msg);
            }

            // Check video codec.
            switch (codecpar->codec_id)
            {
            case AV_CODEC_ID_H264:
            case AV_CODEC_ID_HEVC:
            case AV_CODEC_ID_VP9:
            case AV_CODEC_ID_AV1:
                // Do nothing, we like these codecs.
                break;

            default: {
                char msg[128] = {0};
                snprintf(msg, sizeof(msg), "%s [track %d].", avcodec_get_name(codecpar->codec_id), i);
                reporting_context_add(state->reporting_context, path, CLASS_VIDEO_CODEC, msg);
            }
            }
        }
        else if (codecpar->codec_type == AVMEDIA_TYPE_AUDIO)
        {
            if (summary->audio_count == 0)
            {
                summary->first_audio_idx = i;
                summary->first_audio_lang = stream_language(stream);
            }
            summary->audio_count++;

            const char *lang = stream_language(stream);
            if (is_english(lang))
            {
                summary->has_english_audio = true;
            }
            note_language(summary, lang);
        }
        else if (codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE)
        {
            summary->subtitle_count++;
            if (codecpar->codec_id == AV_CODEC_ID_HDMV_PGS_SUBTITLE)
            {
                summary->pgs_subtitle_count++;
            }

            // Track whether any subtitle track is English.
            const char *lang = stream_language(stream);
            if (is_english(lang))
            {
                summary->has_english_subtitle = true;
            }
            note_language(summary, lang);

            // Check that default subtitles are english.
            if (stream->disposition & AV_DISPOSITION_DEFAULT)
            {
                if (!is_english(lang))
                {
                    char msg[128] = {0};
                    snprintf(msg, sizeof(msg), "%s [track %d, %s].", "default", i, lang ? lang : "unknown");
                    reporting_context_add(state->reporting_context, path, CLASS_LANGUAGE_DEFAULT_SUBTITLE, msg);
                }
            }
        }
    }
}

// A single non-English audio track is acceptable when English subtitles are present
// (i.e. a foreign film with English subs). For multi-track files, the first track must be
// English because Plex ignores the default flag and always picks track 0.
static void lint_audio_language(const MediaSummary *summary, const char *path, LinterState *state)
{
    const char *lang = summary->first_audio_lang;
    if (!is_known_language(lang) || is_english(lang))
        return;

    bool exempt = summary->audio_count == 1 && summary->has_english_subtitle;
    if (!exempt)
    {
        char msg[128] = {0};
        snprintf(msg, sizeof(msg), "first audio track is not English [track %d, %s].", summary->first_audio_idx, lang);
        reporting_context_add(state->reporting_context, path, CLASS_LANGUAGE_FIRST_AUDIO, msg);
    }
}

// Flags files where no audio or subtitle track is tagged English, but at least one track is
// tagged with some other known language. Files with only missing/"und" tags are not flagged,
// since untagged tracks are common in English releases and tell us nothing.
static void lint_no_english(const MediaSummary *summary, const char *path, LinterState *state)
{
    if (summary->has_english_audio || summary->has_english_subtitle || summary->first_foreign_lang == NULL)
        return;

    char msg[128] = {0};
    snprintf(msg, sizeof(msg), "No English audio or subtitle tracks [found %s].", summary->first_foreign_lang);
    reporting_context_add(state->reporting_context, path, CLASS_LANGUAGE_NO_ENGLISH, msg);
}

static void lint_subtitle_presence(const MediaSummary *summary, const char *path, LinterState *state)
{
    if (summary->subtitle_count < 1)
    {
        reporting_context_add(state->reporting_context, path, CLASS_SUBTITLES_PRESENCE, "No subtitles found.");
    }
}

// PGS subtitles are bitmap-based, so Plex has to burn them in, forcing a video transcode.
static void lint_subtitle_format(const MediaSummary *summary, const char *path, LinterState *state)
{
    if (summary->subtitle_count > 0 && summary->pgs_subtitle_count == summary->subtitle_count)
    {
        reporting_context_add(state->reporting_context, path, CLASS_SUBTITLES_FORMAT, "Only PGS subtitles found.");
    }
}

static void lint_path(const char *path, LinterState *state)
{
    // Check for forbidden characters in the file path.
    const char *relative = g_path_skip_root(path);
    char **parts = g_strsplit_set(relative ? relative : path, "/\\", 0);
    for (int i = 0; parts[i] != NULL; i++)
    {
        if (g_regex_match(state->forbidden_chars_regex, parts[i], 0, NULL))
        {
            reporting_context_add(state->reporting_context, path, CLASS_NAMING_FORBIDDEN,
                                  "Forbidden characters in file path.");
            break;
        }
    }
    g_strfreev(parts);

    // Movie files should have a year in the file name.
    if (g_str_match_string("movies", path, TRUE))
    {
        if (!g_regex_match(state->movie_year_regex, path, 0, NULL))
        {
            reporting_context_add(state->reporting_context, path, CLASS_NAMING_MOVIE,
                                  "Movie year does not match (0000).");
        }
    }
    // TV files should have a season and episode in the file name.
    else if (g_str_match_string("tv", path, TRUE))
    {
        if (!g_regex_match(state->tv_naming_regex, path, 0, NULL))
        {
            reporting_context_add(state->reporting_context, path, CLASS_NAMING_TV, "TV episode does not match S00E00.");
        }
    }
}

void lint_media_file(char *file_path, LinterState *state)
{
    printf(".");
    fflush(stdout);

    lint_path(file_path, state);

    AVFormatContext *ifmt_ctx = avformat_alloc_context();

    // Require strict input format compliance.
    ifmt_ctx->strict_std_compliance = FF_COMPLIANCE_VERY_STRICT;

    // Blow up on decoding errors.
    ifmt_ctx->error_recognition |= AV_EF_CRCCHECK;
    ifmt_ctx->error_recognition |= AV_EF_BITSTREAM;
    ifmt_ctx->error_recognition |= AV_EF_BUFFER;
    ifmt_ctx->error_recognition |= AV_EF_EXPLODE;
    ifmt_ctx->error_recognition |= AV_EF_CAREFUL;
    ifmt_ctx->error_recognition |= AV_EF_COMPLIANT;
    ifmt_ctx->error_recognition |= AV_EF_AGGRESSIVE;

    int ret = avformat_open_input(&ifmt_ctx, file_path, NULL, NULL);
    if (ret < 0)
    {
        char errbuf[AV_ERROR_MAX_STRING_SIZE] = {0};
        av_strerror(ret, errbuf, sizeof(errbuf));
        reporting_context_add(state->reporting_context, file_path, CLASS_FORMAT_UNSUPPORTED, errbuf);

        g_free(file_path);
        avformat_free_context(ifmt_ctx);
        return;
    }

    g_atomic_int_inc(state->files_scanned);

    MediaSummary summary = {0};
    probe_streams(ifmt_ctx, &summary, file_path, state);

    lint_audio_language(&summary, file_path, state);
    lint_no_english(&summary, file_path, state);
    lint_subtitle_presence(&summary, file_path, state);
    lint_subtitle_format(&summary, file_path, state);

    g_free(file_path);
    avformat_close_input(&ifmt_ctx);
}
