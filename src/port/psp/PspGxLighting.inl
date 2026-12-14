// Lit combiner chains on the GE. Included once by PspGxBackend.cpp, inside
// its anonymous namespace.
//
// GX combines up to three varying inputs per pixel: the texel T, the lit
// diffuse channel D and the specular channel S. The GE has one fixed
// combiner, followed by its separate specular colour:
//   GU_TFX_MODULATE: T' * P + S      GU_TFX_BLEND: (1 - T) * P + T * E + S
// P is the per-vertex lighting result, emissive + diffuse * D, and T' is the
// texel with its black raised to a constant colour (baked into a copy of the
// texture). A chain is sampled at its extremes, then expressed in whichever
// form lies closer to it. Multiplying the recipe's constants into the GE
// material keeps geometry and lights independent of animated colours.

struct LitProgram {
	u32 key[2];
	bool valid, blend, textured, textureAlpha, rasterAlpha;
	u8 emissive[3], diffuse[3], specular[3], alpha;
	u32 environment, low;
};
LitProgram sLitPrograms[256];
const LitProgram* sLitProgram;
bool sTextureVariantBound;

void evaluateLitChain(s32 texel, s32 diffuse, s32 specular, s32 alpha, s32 (&output)[4])
{
	TevRegister registers[4];
	memcpy(registers, sState.tevRegisters, sizeof(registers));
	for (u32 i = 0; i < MIN(u32(sState.tevStageCount), 16U); ++i) {
		const MaterialStage& stage = sState.stages[i];
		// Other samplers are drawn as separate passes.
		const bool sampled = stage.ordered && stage.texMap == GX_TEXMAP0 && stage.texCoord == GX_TEXCOORD0;
		const s32 level = stage.channel == GX_COLOR0 || stage.channel == GX_COLOR0A0 ? diffuse
		    : stage.channel == GX_COLOR1 || stage.channel == GX_COLOR1A1 ? specular : 0;
		const s32 raster[4] = {level, level, level, alpha};
		bool skipColour = false, skipAlpha = false;
		for (u32 j = 0; j < 4; ++j) {
			if (!sampled && (stage.colour[j] == GX_CC_TEXC || stage.colour[j] == GX_CC_TEXA)) skipColour = true;
			if (!sampled && stage.alpha[j] == GX_CA_TEXA) skipAlpha = true;
		}
		s32 result[4];
		if (!skipColour) for (u32 channel = 0; channel < 3; ++channel)
			result[channel] = tevChannel(registers, stage.colour, stage.op, stage.bias, stage.scale, channel, texel, raster, sState.konstColourSelectors[i]);
		if (!skipAlpha) result[3] = tevChannel(registers, stage.alpha, stage.alphaOp, stage.alphaBias, stage.alphaScale, 3, texel, raster, sState.konstAlphaSelectors[i]);
		if (!skipColour) for (u32 channel = 0; channel < 3; ++channel) registers[stage.output & 3].channel[channel] = result[channel];
		if (!skipAlpha) registers[stage.alphaOutput & 3].channel[3] = result[3];
	}
	for (u32 channel = 0; channel < 4; ++channel) output[channel] = registers[GX_TEVPREV].channel[channel];
}

void compileLitProgram(LitProgram& program)
{
	program.valid = false;
	if (sState.tevStageCount == 0 || sState.tevStageCount > 16) return;
	s32 samples[3][2][4], shine[2][4], clear[4];
	for (u32 t = 0; t < 3; ++t) for (u32 d = 0; d < 2; ++d) evaluateLitChain(t == 2 ? 255 : t * 128, d * 255, 0, 255, samples[t][d]);
	for (u32 t = 0; t < 2; ++t) evaluateLitChain(t * 255, 0, 96, 255, shine[t]);
	evaluateLitChain(255, 0, 0, 0, clear);

	bool raster = false;
	program.textured = false;
	f32 errors[2] = {};
	f32 low[3], environment[3];
	for (u32 c = 0; c < 3; ++c) {
		const auto chain = [&](u32 t, f32 d) { return samples[t][0][c] + (samples[t][1][c] - samples[t][0][c]) * d; };
		const f32 highlight = (shine[0][c] - samples[0][0][c] + shine[1][c] - samples[2][0][c]) / 192.0f;
		program.specular[c] = u8(MAX(0.0f, MIN(1.0f, highlight)) * 255.0f + 0.5f);
		raster = raster || program.specular[c];
		for (u32 t = 0; t < 3; ++t) raster = raster || samples[t][0][c] != samples[t][1][c];
		for (u32 d = 0; d < 2; ++d) program.textured = program.textured || abs(samples[0][d][c] - samples[2][d][c]) > 2;
		const f32 bright = chain(2, 0.7f);
		low[c] = bright > 1.0f ? MAX(0.0f, MIN(1.0f, chain(0, 0.7f) / bright)) : 0.0f;
		if (low[c] < 0.06f) low[c] = 0;
		environment[c] = bright;
		for (u32 t = 0; t < 3; ++t) for (f32 d : {0.0f, 0.35f, 0.7f, 1.0f}) {
			const f32 texel = t * 0.5f, modulated = (low[c] + (1 - low[c]) * texel) * chain(2, d);
			const f32 blended = (1 - texel) * chain(0, d) + texel * environment[c];
			errors[0] += fabsf(modulated - chain(t, d)); errors[1] += fabsf(blended - chain(t, d));
		}
	}
	if (!raster) return;
	const bool remapped = low[0] + low[1] + low[2] > 0;
	// Blending needs no texture copy, so prefer it when nearly as good.
	program.blend = program.textured && errors[1] <= errors[0] + (remapped ? 72.0f : 0.0f);
	program.low = program.environment = 0;
	const u32 base = program.textured && !program.blend ? 2 : 0;
	for (u32 c = 0; c < 3; ++c) {
		program.emissive[c] = samples[base][0][c];
		program.diffuse[c] = MAX(0, samples[base][1][c] - samples[base][0][c]);
		if (program.blend) program.environment |= u32(environment[c] + 0.5f) << (c * 8);
		else if (program.textured) program.low |= u32(low[c] * 15.0f + 0.5f) * 17 << (c * 8);
	}
	program.textureAlpha = samples[0][0][3] != samples[2][0][3];
	program.rasterAlpha = clear[3] != samples[2][0][3];
	program.alpha = samples[2][0][3];
	program.valid = true;
}

// Secondary samplers the program leaves to an overlay pass.
bool litOverlay(const MaterialStage& stage)
{
	return secondaryTexturePass(stage) && (stage.texMap != GX_TEXMAP0 || stage.texCoord != GX_TEXCOORD0);
}

bool meshHasNormals();

// The program for the current combiner when the GE should light this mesh.
const LitProgram* litMaterial()
{
	if (sState.materialPass || REMOTE_FLAG(64) || !sState.transform3D || (!sState.diffuseEnabled && !sState.specularEnabled)) return nullptr;
	if (sTevLitDirty) {
		sTevLitDirty = false;
		u32 key[2] = {2166136261U, 0x9e3779b9U};
		const auto mix = [&](const void* data, u32 bytes) {
			const u8* input = static_cast<const u8*>(data);
			for (u32 i = 0; i < bytes; i += 4) {
				u32 word; memcpy(&word, input + i, 4);
				key[0] = (key[0] ^ word) * 16777619U; key[0] ^= key[0] >> 15;
				key[1] = (key[1] + word) * 0x85ebca6bU; key[1] ^= key[1] >> 13;
			}
		};
		const u32 stages = MIN(u32(sState.tevStageCount), 16U);
		mix(&stages, 4);
		mix(sState.stages, stages * sizeof(MaterialStage));
		mix(sState.tevRegisters, sizeof(sState.tevRegisters));
		mix(sState.konstColours, sizeof(sState.konstColours));
		mix(sState.konstColourSelectors, (stages + 3) & ~3U); mix(sState.konstAlphaSelectors, (stages + 3) & ~3U);
		LitProgram& program = sLitPrograms[(key[0] ^ key[0] >> 16) & 255];
		if (program.key[0] != key[0] || program.key[1] != key[1]) {
			program.key[0] = key[0]; program.key[1] = key[1];
			compileLitProgram(program);
		}
		sLitProgram = program.valid ? &program : nullptr;
	}
	return sLitProgram && meshHasNormals() ? sLitProgram : nullptr;
}

u32 scaledColour(const u8 (&scale)[3], u32 colour)
{
	u32 result = 0;
	for (u32 c = 0; c < 3; ++c) result |= scale[c] * ((colour >> (c * 8)) & 255) / 255 << (c * 8);
	return result;
}

u32 guFloat(f32 value) { u32 bits; memcpy(&bits, &value, 4); return bits >> 8; }

// GX positions are in view space, which is the GE's world space here.
void emitGuLight(u32 slot, const GXLightObjPriv& light, bool specular, bool lambert, const u8 (&scale)[3])
{
	u32 type = 1, exponent = 0, cutoff = 0;
	f32 gain = 1, reach[3] = {light.k[0], light.k[1], light.k[2]};
	if (specular) {
		type = 0; reach[0] = 1; reach[1] = reach[2] = 0;
	} else if (light.a[1] != 0 || light.a[2] != 0) {
		const auto cone = [&](f32 x) { return light.a[0] + light.a[1] * x + light.a[2] * x * x; };
		f32 edge = 1;
		while (edge > 0 && cone(edge - 1.0f / 64) > 0) edge -= 1.0f / 64;
		const f32 middle = (1 + edge) / 2, centre = cone(1);
		gain = MAX(0.0f, MIN(1.0f, centre));
		const f32 fall = centre > 1e-4f ? MAX(0.01f, MIN(1.0f, cone(middle) / centre)) : 1;
		type = 2; cutoff = guFloat(MAX(0.0f, edge)); exponent = guFloat(middle < 1 ? MIN(128.0f, logf(fall) / logf(middle)) : 0);
	} else gain = MAX(0.0f, MIN(1.0f, light.a[0]));
	const u8 factor[3] = {u8(scale[0] * gain), u8(scale[1] * gain), u8(scale[2] * gain)};
	const u32 colour = scaledColour(factor, GU_RGBA(light.color.r, light.color.g, light.color.b, 0));
	const f32 sign = specular ? 1.0f / 1048576.0f : 1.0f;
	const u32 vector = slot * 3;
	const u32 commands[16] = {
		(0x5f + slot) << 24 | type << 8 | u32(specular),
		(0x63 + vector) << 24 | guFloat(light.lpos[0] * sign), (0x64 + vector) << 24 | guFloat(light.lpos[1] * sign), (0x65 + vector) << 24 | guFloat(light.lpos[2] * sign),
		(0x6f + vector) << 24 | guFloat(-light.ldir[0]), (0x70 + vector) << 24 | guFloat(-light.ldir[1]), (0x71 + vector) << 24 | guFloat(-light.ldir[2]),
		(0x7b + vector) << 24 | guFloat(reach[0]), (0x7c + vector) << 24 | guFloat(reach[1]), (0x7d + vector) << 24 | guFloat(reach[2]),
		(0x87 + slot) << 24 | exponent, (0x8b + slot) << 24 | cutoff,
		(0x8f + vector) << 24 | (specular || lambert ? 0 : colour), (0x90 + vector) << 24 | (specular || !lambert ? 0 : colour),
		(0x91 + vector) << 24 | (specular ? colour : 0), 0,
	};
	emitGuWords<16>(commands);
}

void applyLitMaterial(const LitProgram& program, bool vertexColours)
{
	static const u8 whole[3] = {255, 255, 255};
	const bool shiny = sState.specularLightLoaded && sState.specularEnabled && (program.specular[0] | program.specular[1] | program.specular[2]);
	// Vertex colours replace the GE material, so scale the lights instead.
	const u8 (&scale)[3] = vertexColours ? program.diffuse : whole;
	const u32 colour = sState.currentColour;
	const u32 alpha = program.rasterAlpha ? (colour >> 24) * program.alpha / 255 : program.alpha;
	setGuEnabled(GU_LIGHTING, true);
	{
		const u32 values[] = {u32(vertexColours)};
		if (guValuesChanged(sState.raster.lightModel, values, 65536)) {
			const u32 commands[4] = {0x53000000 | u32(vertexColours ? GU_AMBIENT_AND_DIFFUSE : 0), 0x5e000001, 0x5b000000 | guFloat(35.0f), 0x5d0000ff};
			emitGuWords<4>(commands);
		}
	}
	const u32 diffuse = scaledColour(program.diffuse, colour);
	setGuMaterialColour(diffuse | alpha << 24);
	{
		const u32 values[] = {GU_RGBA(program.emissive[0], program.emissive[1], program.emissive[2], 0), diffuse,
			shiny ? scaledColour(program.specular, GU_RGBA(sState.specularMaterial.r, sState.specularMaterial.g, sState.specularMaterial.b, 0)) : 0};
		if (guValuesChanged(sState.raster.lightMaterial, values, 16384)) {
			const u32 commands[3] = {0x54000000 | values[0], 0x56000000 | values[1], 0x57000000 | values[2]};
			emitGuWords<3>(commands);
		}
	}
	{
		// An unlit first channel passes the material colour through.
		const u32 values[] = {scaledColour(scale, sState.diffuseEnabled ? sState.ambientColour : 0x00ffffff)};
		if (guValuesChanged(sState.raster.lightAmbient, values, 32768)) sceGuSendCommandi(0x5c, values[0]);
	}
	const u32 mask = sState.diffuseEnabled ? sState.diffuseLights : 0;
	const u32 values[] = {sState.lightRevision, mask | u32(sState.diffuseFunction) << 8, GU_RGBA(scale[0], scale[1], scale[2], 0)};
	if (guValuesChanged(sState.raster.lights, values, 8192)) {
		// The fourth GE light is kept for GX's separate specular light.
		u32 slot = 0;
		for (u32 i = 0; i < 7 && slot < 3; ++i) if (mask & (1U << i)) {
			setGuEnabled(GU_LIGHT0 + slot, true);
			emitGuLight(slot++, sState.lights[i], false, sState.diffuseFunction != GX_DF_NONE, scale);
		}
		for (; slot < 3; ++slot) setGuEnabled(GU_LIGHT0 + slot, false);
		if (sState.specularLightLoaded) emitGuLight(3, sState.specularLight, true, false, whole);
	}
	setGuEnabled(GU_LIGHT3, shiny);
}

// Select the texture copy a program needs, or the plain one again.
void bindLitTexture(const LitProgram* program)
{
	const u32 low = program && sState.textureEnabled ? program->low : 0;
	if ((!low && !sTextureVariantBound) || !sBoundTexture || !sState.textures[0].valid) return;
	const GXTexObjPriv& object = sState.textures[0].object;
	const u32 wrapS = (object.mode0 >> 16) & 0xffff, wrapT = object.mode0 & 0xffff;
	if (!low) { sTextureVariantBound = false; bindTexture(*sBoundTexture, object.mode1, wrapS, wrapT); return; }
	PspGxTexture* plain = sBoundTexture;
	const u32 serial = plain->serial;
	PspGxTexture* variant = convertTexture(reinterpret_cast<void*>(object.image3), object.image0 >> 16, object.image0 & 0xffff, object.format,
	                                       wrapS == GX_MIRROR, wrapT == GX_MIRROR, low);
	if (plain->serial != serial) sBoundTexture = nullptr; // Evicted to make room.
	if (!variant) return;
	variant->gpuEpoch = sMeshCacheEpoch;
	sTextureVariantBound = true;
	bindTexture(*variant, object.mode1, wrapS, wrapT);
}
