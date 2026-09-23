#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <cstddef>
#include <string>

#include "ps2/mmio.h"
#include "recomp/ctx.h"
#include "recomp/mem.h"

using namespace recomp;
using namespace recomp::rt;

namespace {
std::string g_captured;
void capture_sink(const char* bytes, std::size_t len) { g_captured.append(bytes, len); }

struct SinkScope {
    Ctx* ctx = ctx_create();
    SinkScope() {
        g_captured.clear();
        ps2::mmio_set_sio_sink(capture_sink);
    }
    ~SinkScope() {
        ps2::mmio_flush(ctx);
        g_captured.clear();
        ps2::mmio_set_sio_sink(nullptr);
        ctx_destroy(ctx);
    }
};

void sio_puts(Ctx* ctx, const char* s) {
    for (; *s; ++s) mem_write8(ctx, 0x1000F180, static_cast<u8>(*s));
}
}  // namespace

TEST_CASE("mmio: SIO TX byte writes reach the sink line by line") {
    SinkScope s;
    sio_puts(s.ctx, "hello");
    CHECK(g_captured.empty());  // no newline yet: still buffered
    sio_puts(s.ctx, " from EE\n");
    CHECK(g_captured == "hello from EE\n");
    sio_puts(s.ctx, "a\nb\n");
    CHECK(g_captured == "hello from EE\na\nb\n");
}

TEST_CASE("mmio: SIO TX via KSEG1 alias and wider writes take the low byte") {
    SinkScope s;
    mem_write8(s.ctx, 0xB000F180, static_cast<u8>('x'));
    mem_write16(s.ctx, 0x1000F180, 0x1279);  // 'y' = 0x79
    mem_write32(s.ctx, 0x1000F180, 0xAABBCC7A);  // 'z' = 0x7A
    mem_write64(s.ctx, 0x1000F180, 0x000000000000000Aull);  // '\n'
    CHECK(g_captured == "xyz\n");
    // Reads of SIO return 0.
    CHECK(mem_read32(s.ctx, 0x1000F180) == 0);
    CHECK(mem_read8(s.ctx, 0x1000F110) == 0);
}

TEST_CASE("mmio: mmio_flush emits a partial line") {
    SinkScope s;
    sio_puts(s.ctx, "no newline");
    CHECK(g_captured.empty());
    ps2::mmio_flush(s.ctx);
    CHECK(g_captured == "no newline");
    ps2::mmio_flush(s.ctx);  // nothing more buffered
    CHECK(g_captured == "no newline");
}

TEST_CASE("mmio: debug exit sets exit_code/exited and flushes SIO") {
    SinkScope s;
    sio_puts(s.ctx, "bye");
    CHECK_FALSE(s.ctx->exited);
    mem_write32(s.ctx, 0x1000FFF0, 7);
    CHECK(s.ctx->exited);
    CHECK(s.ctx->exit_code == 7);
    CHECK(g_captured == "bye");

    // Negative exit codes survive the u32 round trip.
    s.ctx->exited = false;
    mem_write32(s.ctx, 0xB000FFF0, 0xFFFFFFFFu);
    CHECK(s.ctx->exited);
    CHECK(s.ctx->exit_code == -1);
}

TEST_CASE("mmio: only a 32-bit write triggers debug exit") {
    SinkScope s;
    mem_write8(s.ctx, 0x1000FFF0, 1);
    mem_write16(s.ctx, 0x1000FFF0, 1);
    mem_write64(s.ctx, 0x1000FFF0, 1);
    CHECK_FALSE(s.ctx->exited);
    CHECK(s.ctx->exit_code == 0);
    CHECK(mem_read32(s.ctx, 0x1000FFF0) == 0);
}

TEST_CASE("mmio: unhandled registers read 0 and ignore writes") {
    SinkScope s;
    // TIMER, INTC and GS CSR are modelled since M2.2 (timer_test.cpp), the DMAC channels, GIF
    // and VIF1 since M2.3 (dmac_test.cpp, gif_test.cpp); these still are not.
    CHECK(ps2::mmio_read32(s.ctx, 0x10002000) == 0);  // IPU CMD
    CHECK(ps2::mmio_read64(s.ctx, 0x10004000) == 0);  // VIF0 FIFO
    CHECK(mem_read32(s.ctx, 0x10002010) == 0);  // IPU CTRL
    ps2::mmio_write32(s.ctx, 0x10003800, 0x83);  // VIF0 STAT
    mem_write32(s.ctx, 0x10002010, 0xFFFF);  // IPU CTRL
    CHECK(ps2::mmio_read32(s.ctx, 0x10003800) == 0);
    CHECK_FALSE(s.ctx->exited);
    CHECK(g_captured.empty());
}
