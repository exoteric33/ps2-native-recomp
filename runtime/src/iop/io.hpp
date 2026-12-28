#pragma once

#include <cstdint>
#include <string>

namespace ps2::state {
class Stream;
}

namespace ps2::iop::io {

void state(ps2::state::Stream &s);

int open(const std::string &path, std::uint32_t flags);
int close(int fd);
int read(int fd, std::uint8_t *out, std::uint32_t size);
int write(int fd, const std::uint8_t *data, std::uint32_t size);
std::int64_t seek(int fd, std::int64_t offset, int whence);
bool stat(const std::string &path, std::uint32_t &mode, std::uint32_t &size);
void reset();

// devctl on the disc's device ("cdrom0:"), for an IOP module (ioman #31) and for the EE (FILEIO call 23). `in` is the start of the caller's
// argument, `out` what the request writes into the caller's buffer (`out_size` bytes, 0: nothing).
struct Devctl {
    std::int32_t result = 0;
    std::uint32_t out[2] = {};
    std::uint32_t out_size = 0;
    bool wait = false;  // the console's call returns only when the drive has finished its command
};
bool is_disc_device(const std::string &path);
Devctl disc_devctl(std::uint32_t request, const std::uint32_t (&in)[3]);
// One line in the log for each different request, the first time it comes.
void log_devctl(const char *who, const std::string &path, std::uint32_t request, std::uint32_t in_size, std::uint32_t out_size, std::int32_t result, std::uint32_t ra);

}
