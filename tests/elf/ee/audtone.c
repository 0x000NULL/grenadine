/*
 * audtone: own ps2sdk test program for the HLE audsrv (recomp M4.2, DECISIONS #57).
 *
 * Streams a generated tone through ps2sdk's audsrv the way games do: rom0:LIBSD loaded from the
 * ROM, audsrv.irx embedded in the ELF (bin2c, ps2sdk's own build of it) and started with
 * SifExecModuleBuffer, then for each of two formats a loop of audsrv_wait_audio(chunk) +
 * audsrv_play_audio(chunk), the chunk generated just before it is queued. Plays 32 s at 48000 Hz
 * 16-bit stereo, then 32 s at 22050 Hz 16-bit mono (audsrv converts it), then, after
 * audsrv_set_volume(50), 4 s at 48000 Hz stereo again (the same tone from its start, so the test
 * compares it with the first 4 s: libaudsrv sends vol_values[50 / 4] = 0x0BC2 of the IOP's 0x3FFF,
 * DECISIONS #64), prints what it did and quits audsrv. The tone: a sine sweeping 220 -> 880 Hz
 * every 4 s (left, and mono), and a fifth above it on the right; amplitude 1/2 of full scale.
 * Integer arithmetic only.
 */
#include <stdio.h>

#include <audsrv.h>
#include <iopheap.h>
#include <kernel.h>
#include <loadfile.h>
#include <sifrpc.h>
#include <tamtypes.h>

extern unsigned char audsrv_irx[];
extern unsigned int size_audsrv_irx;

#define SECONDS 32
#define SECONDS_HALF_VOLUME 4
#define CHUNK_BYTES 2048
#define SINE_N 1024 /* one period */

static short sine[SINE_N];
static short chunk[CHUNK_BYTES / 2] __attribute__((aligned(64)));

/* Bhaskara I's approximation, sin(pi t / H) ~ 16 t (H - t) / (5 H^2 - 4 t (H - t)), t in [0, H]. */
static void make_sine(void)
{
	const long long h = SINE_N / 2;
	int i;
	for (i = 0; i < SINE_N / 2; i++) {
		const long long p = (long long)i * (h - i);
		const long long v = 16 * p * 16384 / (5 * h * h - 4 * p);
		sine[i] = (short)v;
		sine[i + SINE_N / 2] = (short)-v;
	}
}

/* Phase accumulators: 32-bit fractions of one cycle. */
static unsigned int phase_l, phase_r;

static unsigned int step(int hz_times_16, int rate)
{
	return (unsigned int)(((unsigned long long)hz_times_16 << 28) / (unsigned int)rate);
}

/* Fills `frames` frames for output frame number `n` onwards at `rate`. */
static void fill(int frames, int channels, int rate, unsigned int n)
{
	int i;
	for (i = 0; i < frames; i++, n++) {
		/* Sweep position within 4 s, 0..65535. */
		const unsigned int pos = (unsigned int)(((unsigned long long)(n % (4u * rate)) << 16) / (4u * rate));
		const int hz16 = 220 * 16 + (int)((660u * 16u * pos) >> 16);
		phase_l += step(hz16, rate);
		phase_r += step(hz16 * 3 / 2, rate);
		if (channels == 2) {
			chunk[2 * i] = sine[phase_l >> 22];
			chunk[2 * i + 1] = sine[phase_r >> 22];
		} else {
			chunk[i] = sine[phase_l >> 22];
		}
	}
}

static int play(int rate, int channels, int seconds)
{
	struct audsrv_fmt_t fmt;
	const int frame_bytes = 2 * channels;
	const int frames = CHUNK_BYTES / frame_bytes;
	const unsigned int total = (unsigned int)rate * (unsigned int)seconds;
	unsigned int n = 0;
	int chunks = 0, bytes = 0, short_writes = 0, ret;

	fmt.freq = rate;
	fmt.bits = 16;
	fmt.channels = channels;
	ret = audsrv_set_format(&fmt);
	printf("audtone: set_format %d Hz 16-bit %s: %d\n", rate, channels == 2 ? "stereo" : "mono", ret);
	if (ret != 0)
		return -1;
	phase_l = phase_r = 0;
	while (n < total) {
		fill(frames, channels, rate, n);
		ret = audsrv_wait_audio(CHUNK_BYTES);
		if (ret != 0) {
			printf("audtone: wait_audio failed: %d\n", ret);
			return -1;
		}
		ret = audsrv_play_audio((const char *)chunk, CHUNK_BYTES);
		if (ret != CHUNK_BYTES)
			short_writes++;
		bytes += ret;
		chunks++;
		n += frames;
	}
	printf("audtone: played %d bytes in %d chunks of %d (%d s), %d short writes\n", bytes, chunks, CHUNK_BYTES,
	       seconds, short_writes);
	return 0;
}

int main(int argc, char *argv[])
{
	int ret, modres = -1;

	(void)argc;
	(void)argv;
	sceSifInitRpc(0);
	SifInitIopHeap();
	make_sine();

	ret = SifLoadModule("rom0:LIBSD", 0, NULL);
	printf("audtone: rom0:LIBSD %s\n", ret >= 0 ? "loaded" : "failed");
	ret = SifExecModuleBuffer(audsrv_irx, size_audsrv_irx, 0, NULL, &modres);
	printf("audtone: audsrv.irx (%u bytes, embedded) %s, start result %d\n", size_audsrv_irx,
	       ret >= 0 ? "loaded" : "failed", modres);
	if (ret < 0)
		return 1;
	ret = audsrv_init();
	printf("audtone: audsrv_init %d\n", ret);
	if (ret != 0)
		return 1;
	printf("audtone: set_volume %d\n", audsrv_set_volume(MAX_VOLUME));

	if (play(48000, 2, SECONDS) != 0 || play(22050, 1, SECONDS) != 0) {
		audsrv_quit();
		return 1;
	}
	printf("audtone: set_volume(50) %d\n", audsrv_set_volume(50));
	if (play(48000, 2, SECONDS_HALF_VOLUME) != 0) {
		audsrv_quit();
		return 1;
	}
	audsrv_quit();
	printf("audtone: done\n");
	return 0;
}
