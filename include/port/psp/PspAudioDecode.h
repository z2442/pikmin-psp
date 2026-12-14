#pragma once
#include "types.h"
#include <stdint.h>

namespace PikminPsp {
// Exact old start+(target-start)*sample/80 ramp, with divisions only when
// preparing a voice. Remainder accumulation preserves truncation toward zero.
class AudioVolumeRamp {
public:
	AudioVolumeRamp(s32 start, s32 target) : value(start), remainder(0) {
		s32 delta = target-start;
		step = delta/80; fraction = delta%80;
		direction = fraction < 0 ? -1 : 1;
		if (fraction < 0) fraction = -fraction;
	}
	s32 next() {
		s32 result = value;
		value += step; remainder += fraction;
		if (remainder >= 80) { value += direction; remainder -= 80; }
		return result;
	}
private:
	s32 value, step, fraction, remainder, direction;
};

// Wave data remains immutable during a voice. Remember the cache lines
// acquired by the ME so adjacent AFC blocks can reuse the same clean data.
struct AudioSampleWindow {
	uintptr_t begin = 0, end = 0;
	bool acquire(uintptr_t address, u32 bytes) {
		if (address >= begin && address+bytes <= end) return false;
		begin = address & ~uintptr_t(63); end = (address+bytes+63) & ~uintptr_t(63);
		return true;
	}
};

inline s16 audioClamp(s32 value)
{
	return value < -32768 ? -32768 : value > 32767 ? 32767 : value;
}

// Nintendo AFC: one predictor/scale byte followed by 16 signed samples.
// HQ uses eight packed nibble bytes; LQ uses four packed two-bit bytes.
inline void audioDecodeAfc(const u8* source, s16* output, s32& history1, s32& history2, bool lowQuality = false)
{
	static const s16 coefficients[16][2] = {
		{0, 0}, {2048, 0}, {0, 2048}, {1024, 1024}, {4096, -2048}, {3584, -1536},
		{3072, -1024}, {4608, -2560}, {4200, -2248}, {4800, -2300}, {5120, -3072},
		{2048, -2048}, {1024, -1024}, {-1024, 1024}, {-1024, 0}, {-2048, 0}
	};
	const s16* c = coefficients[source[0] & 15];
	const s32 scale = 1 << (source[0] >> 4);
	for (unsigned i = 0; i < 16; ++i) {
		s32 sample;
		if (lowQuality) {
			sample = (source[1 + i / 4] >> (6 - 2 * (i & 3))) & 3;
			if (sample >= 2) sample -= 4;
			sample *= 4;
		} else {
			sample = (source[1 + i / 2] >> ((i & 1) ? 0 : 4)) & 15;
			if (sample >= 8) sample -= 16;
		}
		// Products fit in 32 bits; add the residual after the predictor shift
		// so malformed maximum-scale blocks cannot overflow a signed accumulator.
		s32 value = sample * scale + ((history1 * c[0] + history2 * c[1]) >> 11);
		output[i] = audioClamp(value);
		history2 = history1;
		history1 = output[i];
	}
}
}
