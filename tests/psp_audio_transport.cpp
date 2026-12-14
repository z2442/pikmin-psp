#include "../src/port/psp/PspAudioStream.cpp"
#include "../src/jaudio/dspinterface.c"
#include "port/psp/PspAudioMixerJob.h"
#include <cassert>
#include <cstdio>

static u32 cpuWriteBytes, cpuReadBytes, meWriteBytes, meReadBytes, channelFlushes;
static u32 storagePosition, asyncDelay, asyncPolls, asyncWaits;
static int asyncBytes = -1;
static void resetCounts() { cpuWriteBytes = cpuReadBytes = meWriteBytes = meReadBytes = channelFlushes = 0; }
extern "C" {
void sceKernelDcacheWritebackRange(const void*, unsigned int bytes) { cpuWriteBytes += bytes; }
void sceKernelDcacheInvalidateRange(const void*, unsigned int bytes) { cpuReadBytes += bytes; }
void meLibDcacheInvalidateRange(u32, u32 bytes) { meReadBytes += bytes; }
void meLibDcacheWritebackRange(u32, u32 bytes) { meWriteBytes += bytes; }
// Storage holds an increasing byte pattern; asynchronous reads stay pending
// until asyncDelay polls have passed.
int sceIoRead(SceUID, void* destination, SceSize bytes) { for (u32 i = 0; i < bytes; ++i) static_cast<u8*>(destination)[i] = storagePosition++ * 7; return bytes; }
int sceIoReadAsync(SceUID file, void* destination, SceSize bytes) { assert(asyncBytes < 0 && uintptr_t(destination) % 64 == 0); asyncBytes = sceIoRead(file, destination, bytes); asyncPolls = asyncDelay; return 0; }
int sceIoPollAsync(SceUID, SceInt64* result) { assert(asyncBytes >= 0); if (asyncPolls) { --asyncPolls; return 1; } *result = asyncBytes; asyncBytes = -1; return 0; }
int sceIoWaitAsync(SceUID, SceInt64* result) { assert(asyncBytes >= 0); *result = asyncBytes; asyncBytes = -1; ++asyncWaits; return 0; }
int sceIoClose(SceUID) { return 0; }
void DCFlushRange(void*, u32) { ++channelFlushes; }
void DCFlushRangeNoSync(void*, u32) { ++channelFlushes; }
}

int main()
{
	using namespace PikminPsp;
	Init_StreamAudio();
	const u32 stateBytes = sizeof(sStream) - sizeof(sStream.input);
	assert(sizeof(sStream) % 64 == 0 && stateBytes < 512);
	resetCounts();
	audioStreamCpuPublish(); audioStreamMeAcquire(); audioStreamMePublish(); audioStreamCpuAcquire();
	assert(cpuWriteBytes == sizeof(sStream));
	assert(meReadBytes == sizeof(sStream));
	assert(meWriteBytes == stateBytes && cpuReadBytes == stateBytes);
	resetCounts();
	for (u32 i = 0; i < 400; ++i) {
		audioStreamCpuPublish(); audioStreamMeAcquire(); audioStreamMePublish(); audioStreamCpuAcquire();
	}
	assert(cpuWriteBytes == 400 * stateBytes && meReadBytes == 400 * stateBytes);
	assert(meWriteBytes == 400 * stateBytes && cpuReadBytes == 400 * stateBytes);

	// Refill preserves unconsumed bytes and republishes input exactly once.
	sFile = 3; sStream.available = 12; sStream.cursor = 8; sStream.remainingBytes = sUnreadBytes = 64;
	memset(sStream.input + 8, 0x33, 4);
	u32 oldGeneration = sStream.inputGeneration;
	asyncDelay = 3;
	audioStreamUpdate();
	assert(sReadPending && sStream.inputGeneration == oldGeneration); // Nothing arrived yet.
	audioStreamUpdate();
	assert(sStream.inputGeneration != oldGeneration);
	assert(sStream.available == 68 && sStream.cursor == 0 && sStream.remainingBytes == 0);
	for (u32 i = 0; i < 68; ++i) assert(sStream.input[i] == (i < 4 ? 0x33 : u8((i - 4) * 7)));
	{
		// A long stream delivers every byte in order, and only waits when the
		// decoder is about to run dry.
		const u32 total = 100000;
		sFile = 3; sStream.finished = false; sStream.available = sStream.cursor = 0;
		sStream.remainingBytes = sUnreadBytes = total; storagePosition = 0; asyncDelay = 5; asyncWaits = 0;
		sReadAheadCursor = sReadAheadBytes = 0;
		u32 seen = 0;
		for (u32 tick = 0; tick < 20000 && seen < total; ++tick) {
			audioStreamUpdate();
			u32 take = sStream.available - sStream.cursor; if (take > 90) take = 90;
			for (u32 i = 0; i < take; ++i) assert(sStream.input[sStream.cursor + i] == u8((seen + i) * 7));
			sStream.cursor += take; seen += take;
		}
		assert(seen == total && !sStream.remainingBytes && !sUnreadBytes && asyncWaits <= 1);
		// Closing with a read in flight must finish it first.
		sStream.finished = false; sStream.remainingBytes = sUnreadBytes = 50000; audioStreamUpdate();
		assert(sReadPending); StreamSyncStopAudio(0); assert(!sReadPending && asyncBytes < 0 && sFile < 0);
		sFile = 3; sStream.available = 68; sStream.cursor = 0; streamInputChanged();
	}
	resetCounts();
	audioStreamCpuPublish(); audioStreamMeAcquire();
	assert(cpuWriteBytes == sizeof(sStream) && meReadBytes == sizeof(sStream));
	resetCounts();
	audioStreamCpuPublish(); audioStreamMeAcquire();
	assert(cpuWriteBytes == stateBytes && meReadBytes == stateBytes);
	// Reset must not reuse a generation that the ME has already seen.
	oldGeneration = sStream.inputGeneration;
	Init_StreamAudio(); assert(sStream.inputGeneration != oldGeneration);
	resetCounts(); audioStreamCpuPublish(); audioStreamMeAcquire();
	assert(cpuWriteBytes == sizeof(sStream) && meReadBytes == sizeof(sStream));
	DSPchannel_* channel = GetDspHandle(3);
	channel->enabled = 1; channel->resamplingRatio = 1234;
	DSP_FlushChannel(3); DSP_FlushBuffer();
	assert(channelFlushes == 0 && channel->enabled == 1 && channel->resamplingRatio == 1234);
	// Match every consumed field, then check that ME results change only the
	// same completion/reset/volume fields as the original full-block transport.
	DSPchannel_ original;
	u8* bytes = reinterpret_cast<u8*>(&original);
	for (u32 i = 0; i < sizeof(original); ++i) bytes[i] = (i * 37 + 19) & 255;
	AudioMixerChannel packed;
	audioReadMixerChannel(packed, original);
	assert(packed.baseAddress == original.baseAddress && packed.loopAddress == original.loopAddress);
	assert(packed.loopStartPosition == original.loopStartPosition);
	assert(packed.enabled == original.enabled && packed.done == original.done && packed.resetVpb == original.resetVpb);
	assert(packed.endRequested == original.endRequested && packed.useConstantSample == original.useConstantSample);
	assert(packed.samplesSourceType == original.samplesSourceType && packed.isLooping == original.isLooping);
	assert(packed.resamplingRatio == original.resamplingRatio && packed.loopYN1 == original.loopYN1 && packed.loopYN2 == original.loopYN2);
	assert(!memcmp(packed.mixChannels, original.mixChannels, sizeof(packed.mixChannels)));
	packed.done = 1; packed.resetVpb = 0;
	DSPchannel_ expected = original, returned = original;
	expected.done = 1; expected.resetVpb = 0;
	for (u32 i = 0; i < 6; ++i) {
		packed.mixChannels[i].currentVolume = 100 + i;
		expected.mixChannels[i].currentVolume = 100 + i;
	}
	audioWriteMixerChannel(returned, packed);
	assert(!memcmp(&returned, &expected, sizeof(returned)));
	// Sparse jobs retain original channel IDs and leave inactive DSP state alone.
	DSPchannel_ voices[64] = {};
	AudioMixerJob job = {};
	audioPackMixerJob(job, voices);
	assert(job.channelCount == 0);
	assert(audioMixerJobBytes(job) == offsetof(AudioMixerJob, channels));
	voices[3] = original; voices[3].enabled = 1; voices[3].done = 0;
	voices[61] = voices[3];
	voices[9] = voices[3]; voices[9].done = 1;
	audioPackMixerJob(job, voices);
	assert(job.channelCount == 2 && job.channelIds[0] == 3 && job.channelIds[1] == 61);
	assert(audioMixerJobBytes(job) % 64 == 0 && audioMixerJobBytes(job) < sizeof(job));
	assert(!memcmp(&job.channels[0], &job.channels[1], sizeof(AudioMixerChannel)));
	DSPchannel_ inactive = voices[9];
	job.channels[0].done = 1; job.channels[1].mixChannels[2].currentVolume = 321;
	audioUnpackMixerJob(voices, job);
	assert(voices[3].done == 1 && voices[61].mixChannels[2].currentVolume == 321);
	assert(!memcmp(&inactive, &voices[9], sizeof(inactive)));
	// Completion and channel reuse must not associate a new voice with the
	// decoder history of the previous packed slot.
	voices[0] = voices[61];
	audioPackMixerJob(job, voices);
	assert(job.channelCount == 2 && job.channelIds[0] == 0 && job.channelIds[1] == 61);
	for (u32 i = 0; i < 64; ++i) { voices[i].enabled = 1; voices[i].done = 0; }
	audioPackMixerJob(job, voices);
	assert(job.channelCount == 64 && audioMixerJobBytes(job) == sizeof(job));
	for (u32 i = 0; i < 64; ++i) assert(job.channelIds[i] == i);
	printf("ME channel snapshot: %u -> %u bytes/channel, return fields preserved\n", (unsigned)sizeof(original), (unsigned)sizeof(packed));
	printf("PSP audio transport: unchanged stream exchange %u -> %u bytes/job per cache operation; refill/reset/channel ownership checks passed\n", (unsigned)sizeof(sStream), (unsigned)stateBytes);
}
