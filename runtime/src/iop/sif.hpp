#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace ps2::state {
class Stream;
}

namespace ps2::sif {

void state(ps2::state::Stream &s);

using HleServer = std::function<bool(std::uint32_t method, std::uint32_t args, std::uint32_t args_size, std::uint32_t ret, std::uint32_t ret_size)>;

void reset();
std::uint32_t get_reg(std::uint32_t reg);
void set_reg(std::uint32_t reg, std::uint32_t value);
std::uint32_t set_dma(std::uint32_t transfers, std::uint32_t count);
int dma_stat(std::uint32_t id);
void packet_processed();
void pump();
void dump();
// For the F9 report's thread list, all read-only: the RPC call (to which server, which function) an EE semaphore waits
// for, empty when none; one line per call the EE has sent and the IOP has not answered; what an IOP thread in an RPC wait (queue 0: a bind or a
// call it made) is waiting for.
std::string rpc_call_of_ee_semaphore(int sema);
std::string open_calls_text();
std::string iop_thread_rpc_wait(int thread, int queue);
std::string iop_thread_running_call(std::uint32_t endpoint);  // for iop::dump(): the unanswered call of the server this thread serves
// How many SIF commands with this id came from the EE with no IOP handler for them this run (dropped, as the console does).
std::uint64_t unhandled_commands(std::uint32_t cid);

// `thread`: the IOP thread that serves the server on the console. Servers with the same value take their calls one after the other: a call
// that comes while the thread holds another (its function returned false and the answer waits for complete_call) waits its turn. 0 means
// a thread of its own. kHleNoQueue is for a server whose held calls are never answered (a call that waits for an event that does not
// come here): it never keeps a later call waiting.
constexpr std::uint32_t kHleNoQueue = 0xFFFFFFFFu;
void register_hle_server(std::uint32_t id, HleServer server, std::uint32_t thread = 0);
std::optional<std::uint32_t> held_method(std::uint32_t id);
void complete_call(std::uint32_t id);

}
