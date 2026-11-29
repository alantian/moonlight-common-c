// Shared host-capability vectors (tests/vectors/capability): check the RTSP DESCRIBE
// decisions moonlight-common-c makes for each describe/<name>.sdp against <name>.expect,
// and that every vector listed in MANIFEST exists. The serverinfo and app-list vectors
// are checked by each client's own tests.
// Usage: test_capability_vectors <path to tests/vectors/capability>
#include "../src/VideoFormats.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_FILE (64 * 1024)
#define MAX_LINE 512

static int failures;

static char* readFile(const char* dir, const char* name, const char* ext) {
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s%s", dir, name, ext);
    FILE* f = fopen(path, "rb");
    if (f == NULL) {
        fprintf(stderr, "FAIL missing %s\n", path);
        failures++;
        return NULL;
    }
    char* buf = malloc(MAX_FILE + 1);
    size_t len = buf ? fread(buf, 1, MAX_FILE, f) : 0;
    fclose(f);
    if (buf == NULL) {
        return NULL;
    }
    buf[len] = '\0';
    return buf;
}

static void trim(char* s) {
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == '\r' || s[len - 1] == '\n')) {
        s[--len] = '\0';
    }
    size_t start = 0;
    while (s[start] == ' ' || s[start] == '\t') {
        start++;
    }
    memmove(s, s + start, len - start + 1);
}

// Value of `key` in an .expect file (no client overrides apply to common-c).
// Returns 0 if absent.
static int expectValue(const char* expect, const char* key, char* out, size_t outLen) {
    const char* line = expect;
    while (line != NULL && *line != '\0') {
        const char* nl = strchr(line, '\n');
        size_t len = nl ? (size_t)(nl - line) : strlen(line);
        char buf[MAX_LINE];
        if (len >= sizeof(buf)) {
            len = sizeof(buf) - 1;
        }
        memcpy(buf, line, len);
        buf[len] = '\0';
        trim(buf);
        char* eq = strchr(buf, '=');
        if (buf[0] != '#' && eq != NULL) {
            *eq = '\0';
            char* k = buf;
            char* v = eq + 1;
            trim(k);
            trim(v);
            if (strcmp(k, key) == 0) {
                snprintf(out, outLen, "%s", v);
                return 1;
            }
        }
        line = nl ? nl + 1 : NULL;
    }
    return 0;
}

static void check(const char* vector, const char* expect, const char* key, const char* actual) {
    char expected[MAX_LINE];
    if (!expectValue(expect, key, expected, sizeof(expected))) {
        fprintf(stderr, "FAIL %s: no expectation for %s\n", vector, key);
        failures++;
    }
    else if (strcmp(expected, actual) != 0) {
        fprintf(stderr, "FAIL %s: %s expected '%s', got '%s'\n", vector, key, expected, actual);
        failures++;
    }
    else {
        printf("PASS %s: %s=%s\n", vector, key, actual);
    }
}

static const char* videoName(int format) {
    switch (format) {
    case 0: return "NONE";
    case VIDEO_FORMAT_H264: return "H264";
    case VIDEO_FORMAT_H264_HIGH8_444: return "H264_HIGH8_444";
    case VIDEO_FORMAT_H265: return "H265";
    case VIDEO_FORMAT_H265_MAIN10: return "H265_MAIN10";
    case VIDEO_FORMAT_AV1_MAIN8: return "AV1_MAIN8";
    case VIDEO_FORMAT_AV1_MAIN10: return "AV1_MAIN10";
    case VIDEO_FORMAT_MPEG2: return "MPEG2";
    case VIDEO_FORMAT_H263P: return "H263P";
    case VIDEO_FORMAT_PYROWAVE: return "PYROWAVE";
    case VIDEO_FORMAT_PYROWAVE_444: return "PYROWAVE_444";
    case VIDEO_FORMAT_PYROWAVE_HDR10: return "PYROWAVE_HDR10";
    case VIDEO_FORMAT_PYROWAVE_HDR10_444: return "PYROWAVE_HDR10_444";
    default: return "OTHER";
    }
}

static const char* audioName(int codec) {
    switch (codec) {
    case AUDIO_CODEC_AC3: return "AC3";
    case AUDIO_CODEC_EAC3: return "EAC3";
    default: return "OPUS";
    }
}

// Codec negotiated as RtspConnection.c does: the PW-2 decision first, then chooseVideoFormat().
static int negotiate(int formats, int scm, const char* sdp) {
    PYROWAVE_DESCRIBE_DECISION decision;
    decidePyroWaveForDescribe(formats, scm, sdp, &decision);
    return chooseVideoFormat(decision.negotiableVideoFormats, scm, sdp);
}

static void checkDescribe(const char* dir, const char* name) {
    char* sdp = readFile(dir, name, ".sdp");
    char* expect = readFile(dir, name, ".expect");
    char value[MAX_LINE];
    if (sdp == NULL || expect == NULL) {
        free(sdp);
        free(expect);
        return;
    }
    if (!expectValue(expect, "scm", value, sizeof(value))) {
        fprintf(stderr, "FAIL %s: no scm\n", name);
        failures++;
        free(sdp);
        free(expect);
        return;
    }
    const int scm = (int)strtoul(value, NULL, 10);

    // The production DESCRIBE parser (parseSdpAttributeToToken) via the PW-2 decision.
    PYROWAVE_DESCRIBE_DECISION decision;
    decidePyroWaveForDescribe(VIDEO_FORMAT_H264 | VIDEO_FORMAT_PYROWAVE, scm, sdp, &decision);
    check(name, expect, "pyrowave.offered", decision.hostPyroWaveCapable ? "1" : "0");
    check(name, expect, "pyrowave.launch_scoped", decision.launchScoped ? "1" : "0");
    check(name, expect, "pyrowave.bitstream", decision.bitstreamId);
    check(name, expect, "pyrowave.bitstream_compatible", decision.bitstreamCompatible ? "1" : "0");
    check(name, expect, "pyrowave.fallback", decision.fallback ? "1" : "0");

    check(name, expect, "video.h264+pyrowave",
          videoName(negotiate(VIDEO_FORMAT_H264 | VIDEO_FORMAT_PYROWAVE, scm, sdp)));
    check(name, expect, "video.h264+pyrowave+pyrowave_hdr10",
          videoName(negotiate(VIDEO_FORMAT_H264 | VIDEO_FORMAT_PYROWAVE | VIDEO_FORMAT_PYROWAVE_HDR10, scm, sdp)));
    check(name, expect, "video.mpeg2", videoName(negotiate(VIDEO_FORMAT_MPEG2, scm, sdp)));
    check(name, expect, "audio.ac3+eac3.2ch",
          audioName(chooseAudioCodec(AUDIO_CODEC_AC3 | AUDIO_CODEC_EAC3, 2, sdp)));

    free(sdp);
    free(expect);
}

int main(int argc, char** argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s <tests/vectors/capability>\n", argv[0]);
        return 2;
    }
    const char* root = argv[1];
    char* manifest = readFile(root, "MANIFEST", "");
    if (manifest == NULL) {
        return 1;
    }

    int entries = 0;
    for (char* line = strtok(manifest, "\n"); line != NULL; line = strtok(NULL, "\n")) {
        trim(line);
        if (line[0] == '\0' || line[0] == '#') {
            continue;
        }
        entries++;
        char dir[1024];
        const char* slash = strchr(line, '/');
        if (slash == NULL) {
            fprintf(stderr, "FAIL bad MANIFEST entry '%s'\n", line);
            failures++;
            continue;
        }
        snprintf(dir, sizeof(dir), "%s/%.*s", root, (int)(slash - line), line);
        const char* name = slash + 1;
        if (strncmp(line, "describe/", 9) == 0) {
            checkDescribe(dir, name);
        }
        else {
            // Checked by the clients; only make sure the files are there.
            char* data = NULL;
            if (strncmp(line, "serverinfo/", 11) == 0) {
                data = readFile(dir, name, ".xml");
                free(data);
            }
            data = readFile(dir, name, ".expect");
            free(data);
        }
    }
    free(manifest);

    if (entries == 0) {
        fprintf(stderr, "FAIL empty MANIFEST\n");
        failures++;
    }
    if (failures != 0) {
        fprintf(stderr, "%d capability vector check(s) failed\n", failures);
        return 1;
    }
    printf("capability vectors: all checks passed (%d manifest entries)\n", entries);
    return 0;
}
