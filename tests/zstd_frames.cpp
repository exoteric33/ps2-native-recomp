// Feeds Zstandard frames to chdunpack's own decoder (recomp/chdunpack/zstd.cpp) for tests/zstd_check.py, which builds this file with
// that one source and compares every output with the reference decoder's.
// Usage: zstd_frames IN OUT. IN is a list of records: u32 frame length, u32 output capacity, the frame. For each record OUT gets
// u8 status (0 = decoded, 1 = refused), u32 length, then the decoded bytes or the refusal's sentence. All numbers little-endian.
#include <cstdio>
#include <cstring>
#include <vector>

#include "../recomp/chdunpack/codecs.hpp"

static bool read_all(const char *path, std::vector<uint8_t> &out) {
    FILE *f = std::fopen(path, "rb");
    if (!f) return false;
    uint8_t buf[1 << 16];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.insert(out.end(), buf, buf + n);
    std::fclose(f);
    return true;
}

static uint32_t u32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

static void put32(FILE *f, uint32_t v) {
    const uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
    std::fwrite(b, 1, 4, f);
}

int main(int argc, char **argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: zstd_frames IN OUT\n");
        return 2;
    }
    std::vector<uint8_t> in;
    if (!read_all(argv[1], in)) {
        std::fprintf(stderr, "cannot read %s\n", argv[1]);
        return 2;
    }
    FILE *out = std::fopen(argv[2], "wb");
    if (!out) return 2;
    std::vector<uint8_t> dst;
    size_t pos = 0;
    while (pos + 8 <= in.size()) {
        const uint32_t len = u32(&in[pos]), cap = u32(&in[pos + 4]);
        pos += 8;
        if (len > in.size() - pos) {
            std::fprintf(stderr, "record cut off\n");
            return 2;
        }
        // the frame alone in its own buffer, so a read past its end would be a read past the allocation
        const std::vector<uint8_t> frame(in.begin() + (ptrdiff_t)pos, in.begin() + (ptrdiff_t)(pos + len));
        pos += len;
        dst.assign(cap, 0);
        try {
            const size_t n = zstd_decode(frame.data(), frame.size(), dst.data(), dst.size());
            std::fputc(0, out);
            put32(out, (uint32_t)n);
            std::fwrite(dst.data(), 1, n, out);
        } catch (const std::exception &e) {
            const size_t n = std::strlen(e.what());
            std::fputc(1, out);
            put32(out, (uint32_t)n);
            std::fwrite(e.what(), 1, n, out);
        }
    }
    std::fclose(out);
    return 0;
}
