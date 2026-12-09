#pragma once
// Raw deflate (RFC 1951) decoding, shared by the runner (packed games, runtime/src/disc_bundle.cpp) and chdunpack (the "zlib"
// codec of .chd images, recomp/chdunpack/codecs.cpp). Own code, written from RFC 1951; no library.
#include <cstddef>
#include <cstdint>

namespace ps2 {

// Decodes the deflate stream (in, n) into out (capacity cap). Returns true and the number of bytes written in *produced when the
// stream ends properly; returns false with a plain reason in *error for damaged data or output that would not fit in cap. Never
// reads outside (in, n) or writes outside (out, cap), and never throws.
bool inflate_raw(const std::uint8_t *in, std::size_t n, std::uint8_t *out, std::size_t cap, std::size_t *produced, const char **error);

}  // namespace ps2
