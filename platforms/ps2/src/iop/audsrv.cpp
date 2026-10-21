// HLE audsrv RPC server 0x0870884E (M4.2, DECISIONS #57; stream model and output ps2/iop/audio.h).
//
// Behaviour references (read only, nothing copied; LICENSES.md): ps2sdk ee/rpc/audsrv/src
// audsrv_rpc.c + audsrv_rpc.h (the EE client: function numbers, what each call sends - words in
// sbuff, play_audio as {int bytes; data[]} in chunks of at most 16380 bytes - and how many reply
// bytes it reads; audsrv_set_volume sends vol_values[volume / 4], 0..0x3FFF; the EE-side callback
// server it registers under the same id 0x0870884E, function 1 = fill buffer, 2 = CDDA stop) and
// iop/sound/audsrv/src (the IOP server: rpc_server.c's dispatch and return values, audsrv.c's
// init / set_format / wait_audio / play_audio / stop / set_volume / set_threshold / quit and its
// play thread, rpc_client.c's callback: an IOP -> EE sceSifCallRpc with SIF_RPC_M_NOWAIT and an
// end function, at most one in flight).
//
// Timing. The IOP play thread renders one 512-frame block per SPU2 transfer; here period k is
// processed at EE cycle k * kPeriodCycles (audio.h), caught up by iop_sync at the first safe point
// or idle advance at or after it and before every audsrv RPC. After each period, as on the IOP:
// a blocked audsrv_wait_audio whose space is now free is answered, and when a fill-buffer
// threshold is armed and that much space is free, the EE callback is called. If the previous one
// has not ended yet, the call is sent as soon as its end arrives (rpc_client.c: the play thread
// waits on rpc_sema, which the end function signals, then always sends; DECISIONS #64).
//
// Output. Nothing is emitted before the first period that plays (after the first
// audsrv_play_audio); from then on every period is emitted (silence while stopped) until
// audsrv_quit. So the dump starts with the guest's first sound and does not depend on when the
// guest initialized audsrv.
//
// Not modelled (answered without effect, logged once; DECISIONS #57, #64): CDDA, answered as
// cdrom.c does without a disc (initialize_cdda fails on the disc type, -AUDSRV_ERR_NO_DISC, with
// -AUDSRV_ERR_ARGS: play_cd / play_sectors +AUDSRV_ERR_NOT_INITIALIZED, numtracks / track offset
// -AUDSRV_ERR_ARGS, cd type -AUDSRV_ERR_NO_DISC, positions / status / pause / resume / stop 0) and
// the ADPCM voices (init 0; load/play/volume/free -AUDSRV_ERR_FORMAT_NOT_SUPPORTED, is-playing 0).
#include <cstdio>

#include "iop_internal.h"
#include "ps2/iop/audio.h"
#include "ps2/sif.h"

namespace ps2::iop {

namespace {

namespace au = audio;

// audsrv_rpc.h function numbers.
enum : u32 {
    kInit = 0x00,
    kQuit = 0x01,
    kFormatOk = 0x02,
    kSetFormat = 0x03,
    kPlayAudio = 0x04,
    kWaitAudio = 0x05,
    kStopAudio = 0x06,
    kSetVolume = 0x07,
    kSetThreshold = 0x08,
    kPlayCd = 0x09,
    kStopCd = 0x0A,
    kGetCdPos = 0x0B,
    kGetTrackPos = 0x0C,
    kGetNumTracks = 0x0D,
    kGetTrackOffset = 0x0E,
    kPauseCd = 0x11,
    kResumeCd = 0x12,
    kPlaySectors = 0x13,
    kGetCdStatus = 0x14,
    kGetCdType = 0x15,
    kInitAdpcm = 0x16,
    kLoadAdpcm = 0x17,
    kPlayAdpcm = 0x18,
    kSetAdpcmVol = 0x19,
    kAvailable = 0x1A,
    kQueued = 0x1B,
    kFreeAdpcm = 0x1C,
    kIsAdpcmPlaying = 0x1D,
};
constexpr u32 kCbFillBuf = 1;  // EE callback server functions (AUDSRV_FILLBUF_CALLBACK)

// IOP RAM used for the callback client: the BIND / CALL packets the EE echoes back (the EE also
// DMAs a 64-byte end packet to the CALL packet's address) and the client data the replies name.
// Below the server data area (rpc_servers.cpp) and above the IOP command buffer (ps2/sif.h).
constexpr u32 kCbBindPkt = 0x0001F000u;
constexpr u32 kCbCallPkt = 0x0001F040u;
constexpr u32 kCbClient = 0x0001F080u;
constexpr u32 kRpcPacketSize = 64;

enum class Bind { None, Pending, Bound };

struct Audsrv {
    au::Stream stream;
    bool initialized = false;
    bool playing = false;
    bool emitting = false;  // a period has played; every period from here on is output
    u64 next_period = 0;    // index of the next period to process (it ends at next_period * kPeriodCycles)
    bool wait_pending = false;
    u32 wait_bytes = 0;
    u32 threshold = 0;  // fill-buffer callback threshold in bytes (0 = off)
    Bind bind = Bind::None;
    u32 ee_sd = 0;  // EE address of the EE callback server's SifRpcServerData_t
    bool cb_in_flight = false;
    bool cb_wanted = false;  // a callback came due while one was in flight: sent at its end
    u32 rpc_id = 0;
};

Audsrv& A() {
    static Audsrv a;
    return a;
}

void send_bind(Ctx* ctx) {
    Audsrv& a = A();
    u8 p[kRpcPacketSize] = {};
    sif::packet_set_word(p, 4, 0);  // rec_id
    sif::packet_set_word(p, 5, kCbBindPkt);
    sif::packet_set_word(p, 6, ++a.rpc_id);
    sif::packet_set_word(p, 7, kCbClient);
    sif::packet_set_word(p, 8, sif::kServerAudsrv);
    a.bind = Bind::Pending;
    send_cmd_to_ee(ctx, sif::kCmdRpcBind, p, sizeof p);
}

void send_callback(Ctx* ctx, u32 fno) {
    Audsrv& a = A();
    u8 p[kRpcPacketSize] = {};
    sif::packet_set_word(p, 4, 0);  // rec_id
    sif::packet_set_word(p, 5, kCbCallPkt);
    sif::packet_set_word(p, 6, ++a.rpc_id);
    sif::packet_set_word(p, 7, kCbClient);
    sif::packet_set_word(p, 8, fno);
    sif::packet_set_word(p, 9, 0);   // send_size
    sif::packet_set_word(p, 10, 0);  // recvbuf
    sif::packet_set_word(p, 11, 0);  // recv_size
    sif::packet_set_word(p, 12, 1);  // rmode: an end function waits (rpc_client.c)
    sif::packet_set_word(p, 13, a.ee_sd);
    a.cb_in_flight = true;
    send_cmd_to_ee(ctx, sif::kCmdRpcCall, p, sizeof p);
}

/// The play thread's work for one period, then its signals.
void process_period(Ctx* ctx) {
    Audsrv& a = A();
    au::Frame out[au::kPeriodFrames];
    bool underrun = false;
    if (a.playing) {
        underrun = a.stream.period(out);
        a.emitting = true;
    } else {
        for (au::Frame& f : out) f = au::Frame{};
    }
    if (a.emitting) au::emit(out, au::kPeriodFrames, underrun);

    const u32 available = a.stream.available();
    if (a.wait_pending && available >= a.wait_bytes) {
        a.wait_pending = false;
        const Server* srv = find_server(sif::kServerAudsrv);
        if (srv) rpc_complete(ctx, sif::kServerAudsrv, reply_int(srv->buf, au::kErrNoError));
    }
    if (a.bind == Bind::None) send_bind(ctx);  // rpc_client.c retries the bind until the EE has it
    if (a.threshold > 0 && available >= a.threshold && a.bind == Bind::Bound) {
        if (a.cb_in_flight)
            a.cb_wanted = true;  // the IOP's play thread blocks in WaitSema(rpc_sema) until the end
        else
            send_callback(ctx, kCbFillBuf);
    }
}

s32 word(u32 buf, u32 i) { return static_cast<s32>(ram_read32(buf + 4 * i)); }

}  // namespace

void audsrv_sync(Ctx* ctx) {
    Audsrv& a = A();
    while (a.initialized && a.next_period * au::kPeriodCycles <= ctx->cycles) {
        process_period(ctx);
        ++a.next_period;
    }
}

u64 audsrv_next_event(bool wake_only) {
    const Audsrv& a = A();
    if (!a.initialized) return clock::kNever;
    if (wake_only && !a.wait_pending && !(a.threshold > 0 && !a.cb_in_flight)) return clock::kNever;
    return a.next_period * au::kPeriodCycles;
}

void ee_rpc_end(Ctx* ctx, const u8* pkt) {
    Audsrv& a = A();
    const u32 cd = sif::packet_word(pkt, 7), cid = sif::packet_word(pkt, 8);
    if (cd != kCbClient) {
        log_once("RPC_END from the EE for an unknown IOP client", cd, "ignored");
        return;
    }
    if (cid == sif::kCmdRpcBind) {
        const u32 sd = sif::packet_word(pkt, 9);
        // Not registered yet (the EE's callback thread has not run): bind again next period.
        a.ee_sd = sd;
        a.bind = sd ? Bind::Bound : Bind::None;
    } else if (cid == sif::kCmdRpcCall) {
        a.cb_in_flight = false;
        if (a.cb_wanted && a.initialized && a.bind == Bind::Bound) {
            a.cb_wanted = false;
            send_callback(ctx, kCbFillBuf);
        }
        a.cb_wanted = false;
    }
}

u32 audsrv_call(Ctx* ctx, u32 fno, u32 buf, u32 size) {
    audsrv_sync(ctx);  // the ring as of now, not as of the last safe point
    Audsrv& a = A();
    switch (fno) {
    case kInit:
        if (!a.initialized) {
            a.initialized = true;
            a.playing = false;
            a.threshold = 0;
            a.stream.set_format(48000, 16, 2);
            a.stream.set_volume(au::kMaxVolume);
            a.next_period = ctx->cycles / au::kPeriodCycles + 1;
            au::detail::mark_used();
        }
        if (a.bind != Bind::Bound) send_bind(ctx);
        return reply_int(buf, au::kErrNoError);
    case kQuit:
        a.initialized = false;
        a.playing = false;
        a.emitting = false;
        a.threshold = 0;
        a.wait_pending = false;
        a.bind = Bind::None;
        a.ee_sd = 0;
        a.cb_in_flight = false;
        a.cb_wanted = false;
        return reply_int(buf, 0);
    case kFormatOk:
        return reply_int(buf, au::format_supported(word(buf, 0), word(buf, 1), word(buf, 2)) ? 1 : 0);
    case kSetFormat:
        return reply_int(buf, a.stream.set_format(word(buf, 0), word(buf, 1), word(buf, 2)));
    case kPlayAudio: {
        if (!a.initialized) return reply_int(buf, -au::kErrNotInitialized);
        a.playing = true;
        u32 n = static_cast<u32>(word(buf, 0) < 0 ? 0 : word(buf, 0));
        const u32 sent_data = size >= 4 ? size - 4 : 0;
        if (n > sent_data) n = sent_data;  // never past what the client sent
        const u32 sent = a.stream.write(ram_data() + ((buf + 4) & (sif::kIopRamSize - 1)), n);
        return reply_int(buf, static_cast<s32>(sent));
    }
    case kWaitAudio: {
        const s32 bytes = word(buf, 0);
        if (bytes > static_cast<s32>(a.stream.capacity())) return reply_int(buf, au::kErrArgs);
        if (bytes <= 0 || a.stream.available() >= static_cast<u32>(bytes)) return reply_int(buf, au::kErrNoError);
        if (!a.initialized)
            log_once("audsrv wait_audio before audsrv_init", static_cast<u32>(bytes),
                     "blocks forever, as on the IOP (no play thread frees space)");
        a.wait_pending = true;
        a.wait_bytes = static_cast<u32>(bytes);
        return kReplyDeferred;
    }
    case kStopAudio:
        a.playing = false;
        a.threshold = 0;
        a.cb_wanted = false;
        return reply_int(buf, au::kErrNoError);
    case kSetVolume: {
        const s32 v = word(buf, 0);
        // audsrv.c: 0..MAX_VOLUME (0x3FFF, spu.h), else AUDSRV_ERR_ARGS; the EE library sends
        // vol_values[volume / 4] (0..0x3FFF) for its 0..100 scale.
        if (v < 0 || v > static_cast<s32>(au::kMaxVolume)) return reply_int(buf, au::kErrArgs);
        a.stream.set_volume(static_cast<u32>(v));
        return reply_int(buf, au::kErrNoError);
    }
    case kSetThreshold: {
        const s32 amount = word(buf, 0);
        if (amount > static_cast<s32>(a.stream.capacity() / 2)) return reply_int(buf, au::kErrArgs);
        a.threshold = amount > 0 ? static_cast<u32>(amount) : 0;
        return reply_int(buf, 0);
    }
    case kAvailable:
        return reply_int(buf, static_cast<s32>(a.stream.available()));
    case kQueued:
        return reply_int(buf, static_cast<s32>(a.stream.queued()));
    case kPlayCd:
    case kPlaySectors:
        // cdrom.c: initialize_cdda() < 0 -> AUDSRV_ERR_NOT_INITIALIZED (positive, "FIXME").
        log_once("audsrv CDDA function (no disc)", fno, "answers AUDSRV_ERR_NOT_INITIALIZED");
        return reply_int(buf, au::kErrNotInitialized);
    case kGetNumTracks:
    case kGetTrackOffset:
        // initialize_cdda(): the disc type is -AUDSRV_ERR_NO_DISC, not CDDA -> -AUDSRV_ERR_ARGS.
        log_once("audsrv CDDA function (no disc)", fno, "answers -AUDSRV_ERR_ARGS");
        return reply_int(buf, -au::kErrArgs);
    case kGetCdType:
        log_once("audsrv CDDA function (no disc)", fno, "answers -AUDSRV_ERR_NO_DISC");
        return reply_int(buf, -au::kErrNoDisc);
    case kStopCd:
    case kGetCdPos:
    case kGetTrackPos:
    case kPauseCd:
    case kResumeCd:
    case kGetCdStatus:
        log_once("audsrv CDDA function (no disc)", fno, "answers 0");
        return reply_int(buf, 0);
    case kInitAdpcm:
        return reply_int(buf, 0);
    case kLoadAdpcm:
    case kPlayAdpcm:
    case kSetAdpcmVol:
    case kFreeAdpcm:
        log_once("audsrv ADPCM function (not modelled)", fno, "answers -AUDSRV_ERR_FORMAT_NOT_SUPPORTED");
        return reply_int(buf, -au::kErrFormatNotSupported);
    case kIsAdpcmPlaying:
        return reply_int(buf, 0);
    default:
        log_once("audsrv function (unknown)", fno, "answers -1");
        return reply_int(buf, -1);
    }
}

void audsrv_reset() {
    A() = Audsrv{};
    au::detail::stats_reset();
}

}  // namespace ps2::iop
