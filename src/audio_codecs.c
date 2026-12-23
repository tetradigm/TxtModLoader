#include "audio_config.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "audio/stb_vorbis.c"
#undef L
#undef C
#undef R

#define MINIAUDIO_IMPLEMENTATION
#include "audio/miniaudio.h"

static int TML_ParseLoopTagU64(const char* comment, const char* key, uint64_t* outVal) {
    size_t klen = strlen(key);
    size_t i = 0;
    const char* p = NULL;
    char* end = NULL;
    unsigned long long v = 0;

    if (!comment || !key || !outVal) return 0;
    for (i = 0; i < klen; ++i) {
        if (comment[i] == '\0') return 0;
        if (tolower((unsigned char)comment[i]) != tolower((unsigned char)key[i])) {
            return 0;
        }
    }
    if (comment[klen] != '=') return 0;
    p = comment + klen + 1;
    while (*p == ' ' || *p == '\t') ++p;
    if (*p < '0' || *p > '9') return 0;
    v = strtoull(p, &end, 10);
    if (end == p) return 0;
    *outVal = (uint64_t)v;
    return 1;
}

int TML_ReadVorbisLoopTagsW(
    const wchar_t* wpath,
    uint32_t* outSampleRate,
    uint64_t* outTotalFrames,
    int* outHasStart,
    uint64_t* outStart,
    int* outHasLength,
    uint64_t* outLength,
    int* outHasEnd,
    uint64_t* outEnd) {
    FILE* fp = NULL;
    int err = 0;
    stb_vorbis* v = NULL;
    stb_vorbis_info info;
    stb_vorbis_comment cmt;
    int i = 0;

    if (outSampleRate) *outSampleRate = 0;
    if (outTotalFrames) *outTotalFrames = 0;
    if (outHasStart) *outHasStart = 0;
    if (outStart) *outStart = 0;
    if (outHasLength) *outHasLength = 0;
    if (outLength) *outLength = 0;
    if (outHasEnd) *outHasEnd = 0;
    if (outEnd) *outEnd = 0;

    if (!wpath || wpath[0] == L'\0') return 0;

    fp = _wfopen(wpath, L"rb");
    if (!fp) return 0;

    v = stb_vorbis_open_file(fp, 0, &err, NULL);
    if (!v) {
        fclose(fp);
        return 0;
    }

    info = stb_vorbis_get_info(v);
    if (outSampleRate) *outSampleRate = info.sample_rate;
    if (outTotalFrames) {
        unsigned int total = stb_vorbis_stream_length_in_samples(v);
        *outTotalFrames = (uint64_t)total;
    }

    cmt = stb_vorbis_get_comment(v);
    if (cmt.comment_list && cmt.comment_list_length > 0) {
        for (i = 0; i < cmt.comment_list_length; ++i) {
            uint64_t val = 0;
            const char* entry = cmt.comment_list[i];
            if (!entry) continue;
            if (TML_ParseLoopTagU64(entry, "LOOPSTART", &val)) {
                if (outHasStart) *outHasStart = 1;
                if (outStart) *outStart = val;
            } else if (TML_ParseLoopTagU64(entry, "LOOPLENGTH", &val)) {
                if (outHasLength) *outHasLength = 1;
                if (outLength) *outLength = val;
            } else if (TML_ParseLoopTagU64(entry, "LOOPEND", &val)) {
                if (outHasEnd) *outHasEnd = 1;
                if (outEnd) *outEnd = val;
            }
        }
    }

    stb_vorbis_close(v);
    fclose(fp);
    return 1;
}
