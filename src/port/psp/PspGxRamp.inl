// Combiner chains that only mix constants with one texture. Included once by
// PspGxBackend.cpp, inside its anonymous namespace.
//
// The interface recolours pictures with lerp(black, white, texel), and the
// particle presets mix a primary and an environment colour the same way. Any
// such chain is linear in the texel, so the GE reproduces it exactly:
//   GU_TFX_BLEND: (1 - texel) * primary + texel * environment
// Evaluate the chain at three texel values to find both ends of the ramp and
// to reject anything that is not linear. Register operands follow the
// hardware numbering (C0 A0 C1 A1 C2 A2), which the GX_CC_* names of this
// decompilation do not.

struct TevRamp {
	bool active, rasterAlpha, textureAlpha;
	u32 low, high; // ABGR at texel 0 and 255; low's alpha scales the result.
};
TevRamp sTevRamp;
bool sTevRampDirty = true, sTevLitDirty = true;

u8 konstChannel(u32 selector, u32 channel)
{
	if (selector < 8) return MIN(255U, (8 - selector) * 32);
	if (selector >= 12 && selector < 16) return (&sState.konstColours[selector - 12].r)[channel];
	if (selector >= 16 && selector < 32) return (&sState.konstColours[selector & 3].r)[(selector - 16) / 4];
	return 255;
}

s32 tevChannel(const TevRegister* registers, const u8* arguments, u32 op, u32 bias, u32 scale, u32 channel, s32 texel, const s32* raster, u32 konstSelector)
{
	s32 input[4];
	for (u32 i = 0; i < 4; ++i) {
		const u32 argument = arguments[i];
		if (channel < 3) {
			if (argument < 8) input[i] = registers[argument / 2].channel[argument & 1 ? 3 : channel];
			else input[i] = argument == 8 ? texel : argument == 10 ? raster[channel] : argument == 11 ? raster[3] : argument < 13 ? 255 : argument == 13 ? 128
			    : argument == 14 ? konstChannel(konstSelector, channel) : 0;
		} else {
			input[i] = argument < 4 ? registers[argument].channel[3] : argument == 4 ? texel : argument == 5 ? raster[3]
			    : argument == 6 ? konstChannel(konstSelector, 3) : 0;
		}
	}
	for (u32 i = 0; i < 3; ++i) input[i] &= 255; // Only the fourth operand keeps its sign.
	const s32 blend = (input[0] * (255 - input[2]) + input[1] * input[2] + 127) / 255;
	s32 value = input[3] + (op == GX_TEV_SUB ? -blend : blend) + (bias == GX_TB_ADDHALF ? 128 : bias == GX_TB_SUBHALF ? -128 : 0);
	value = scale == GX_CS_DIVIDE_2 ? value / 2 : value << scale;
	return MAX(0, MIN(255, value));
}

void updateTevRamp()
{
	sTevRampDirty = false;
	sTevRamp.active = false;
	const u32 count = sState.tevStageCount;
	if (count == 0 || count > 4) return;
	bool rasterAlpha = false, textured = false;
	for (u32 i = 0; i < count; ++i) {
		const MaterialStage& stage = sState.stages[i];
		if (stage.op > GX_TEV_SUB || stage.alphaOp > GX_TEV_SUB || stage.scale > GX_CS_DIVIDE_2 || stage.alphaScale > GX_CS_DIVIDE_2) return;
		for (u32 j = 0; j < 4; ++j) {
			if (stage.colour[j] == GX_CC_RASC || stage.colour[j] == GX_CC_RASA || stage.colour[j] == GX_CC_TEXA) return;
			if (stage.alpha[j] == GX_CA_RASA) rasterAlpha = true;
			if (stage.colour[j] == GX_CC_TEXC || stage.alpha[j] == GX_CA_TEXA) {
				if (!stage.ordered || stage.texMap != GX_TEXMAP0 || stage.texCoord != GX_TEXCOORD0) return;
				textured = true;
			}
		}
	}
	if (!textured) return;
	static const s32 raster[4] = {255, 255, 255, 255}; // Only its alpha is read.
	s32 result[3][4];
	for (u32 step = 0; step < 3; ++step) {
		const s32 texel = step == 2 ? 255 : step * 128;
		TevRegister registers[4];
		memcpy(registers, sState.tevRegisters, sizeof(registers));
		for (u32 i = 0; i < count; ++i) {
			const MaterialStage& stage = sState.stages[i];
			s32 output[4];
			for (u32 channel = 0; channel < 3; ++channel)
				output[channel] = tevChannel(registers, stage.colour, stage.op, stage.bias, stage.scale, channel, texel, raster, sState.konstColourSelectors[i]);
			output[3] = tevChannel(registers, stage.alpha, stage.alphaOp, stage.alphaBias, stage.alphaScale, 3, texel, raster, sState.konstAlphaSelectors[i]);
			for (u32 channel = 0; channel < 3; ++channel) registers[stage.output & 3].channel[channel] = output[channel];
			registers[stage.alphaOutput & 3].channel[3] = output[3];
		}
		for (u32 channel = 0; channel < 4; ++channel) result[step][channel] = registers[GX_TEVPREV].channel[channel];
	}
	for (u32 channel = 0; channel < 4; ++channel)
		if (fabsf(result[1][channel] - (result[0][channel] * 127 + result[2][channel] * 128) / 255.0f) > 4.0f) return;
	// The GE multiplies texel and primary alpha; a constant alpha also works.
	const bool constantAlpha = result[0][3] == result[2][3];
	if (!constantAlpha && result[0][3] > 4) return;
	sTevRamp.active = true;
	sTevRamp.rasterAlpha = rasterAlpha;
	sTevRamp.textureAlpha = !constantAlpha;
	sTevRamp.low = GU_RGBA(result[0][0], result[0][1], result[0][2], result[2][3]);
	sTevRamp.high = GU_RGBA(result[2][0], result[2][1], result[2][2], 255);
}

bool rampMaterial()
{
	if (sState.materialPass || REMOTE_FLAG(32)) return false;
	if (sTevRampDirty) updateTevRamp();
	return sTevRamp.active;
}

u32 rampPrimaryColour(u32 rasterColour)
{
	if (!sTevRamp.rasterAlpha) return sTevRamp.low;
	return (sTevRamp.low & 0x00ffffff) | ((sTevRamp.low >> 24) * (rasterColour >> 24) / 255) << 24;
}
