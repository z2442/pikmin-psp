#include "Dolphin/gx.h"
#include "Dolphin/os.h"
#include "port/psp/PspPlatform.h"
#include "port/psp/PspPerformance.h"
#include "port/psp/PspGxMeshCache.h"

#include <pspgu.h>
#include <pspgum.h>
#include <pspdisplay.h>
#include <pspge.h>
#include <pspkernel.h>

#include <malloc.h>
#include <math.h>
#include <string.h>
#include <stdio.h>
#include <stddef.h>
#include <algorithm>

#if defined(__mips__)
// PSPSDK's exported list cursor, verified against guInternal.h and this
// SDK's sceGuSendCommandi. Keep its three-field ABI local to this backend.
struct PspGuDisplayList { u32* start; u32* current; int parentContext; };
static_assert(sizeof(PspGuDisplayList) == 12, "PSPSDK display-list ABI");
extern "C" PspGuDisplayList* gu_list;
extern "C" int ge_list_executed[];
#endif

#if defined(PIKMIN_PSP_REMOTE)
// Measurement switches poked by tools/psp_hw (see `psphw.py flags`).
// 1: hold GE submission until present, so CPU and GE never share the bus.
// 2: drop primitives while keeping all CPU work. 4: silence the audio thread.
// 8: scissor to 8x8 pixels (GE vertex cost only). 16: untextured (no texel fetch).
// 32: no combiner ramps. 64: no GE lighting.
extern "C" { __attribute__((used)) volatile u32 gPspRemoteFlags; }
#define REMOTE_FLAG(bit) (gPspRemoteFlags & (bit))
#else
#define REMOTE_FLAG(bit) 0
#endif

namespace {

struct PspGxVertex {
	f32 u;
	f32 v;
	u32 colour;
	f32 x;
	f32 y;
	f32 z;
};

struct PspGxAttribute {
	GXAttrType source;
	GXCompCnt count;
	GXCompType componentType;
	u8 fraction;
	u8* array;
	u8 stride;
};

struct GuRasterState {
	u32 knownEnables, enables, knownValues;
	u32 depthMask[1], depthFunction[1], frontFace[1], blend[5], alpha[3], pixelMask[1];
	u32 textureFunction[2], textureEnvironment[1];
	u32 textureMapping[2];
	Mtx textureGenerationMatrix;
	u32 materialColour[1];
	u32 texture[4], clut[1];
	u32 lights[3], lightMaterial[3], lightAmbient[1], lightModel[1];
};

struct MaterialStage {
	u8 colour[4], op, bias, scale, output, texCoord, channel;
	u8 alpha[4], alphaOp, alphaBias, alphaScale, alphaOutput;
	u16 texMap; bool ordered;
};
struct TevRegister { s16 channel[4]; };
struct MaterialTexGen { GXTexGenType type; GXTexGenSrc source; u32 matrix; };
struct MaterialTexture { GXTexObjPriv object; bool valid; };

struct PspGxState {
	GuRasterState raster;
	GXPrimitive primitive;
	PspGxVertex* vertices;
	u32 expectedVertices;
	u32 vertexCount;
	bool inPrimitive;
	bool transform3D;
	bool textureEnabled;
	bool textureLoadFailed;
	bool verticesPretransformed;
	u32 currentColour;
	u32 particleColour;
	GXColorS10 tevColour0;
	bool multiplyTevColour0;
	GXTevOp tevColourOp;
	GXTevBias tevColourBias;
	GXTevScale tevColourScale;
	bool particleColourEnabled;
	bool paletteColourBlend, paletteFinalColour;
	bool paletteFinalAlphaOp;
	u8 tevStageCount;
	u16 registerAlphaStages;
	GXColor konstColours[4];
	u8 konstAlphaSelectors[16], konstColourSelectors[16];
	TevRegister tevRegisters[4]; // PREV, C0, C1, C2.
	MaterialStage stages[16];
	MaterialTexGen texGens[8];
	MaterialTexture textures[8];
	u8 materialPass;
	u8 materialTexCoord;
	u32 materialPassColour;
	bool normalTextureByPosition;
	bool overlayOrdered;
	// Colour channel 0, its lights and the GE-independent light registers.
	bool diffuseEnabled, vertexMaterial;
	u8 diffuseLights, diffuseFunction;
	u32 ambientColour, lightRevision;
	GXLightObjPriv lights[7];
	bool viewPlanesValid;
	f32 viewPlanes[5][4];
	bool specularEnabled, specularLightLoaded;
	GXLightObjPriv specularLight;
	GXColor specularMaterial;
	Mtx normalMatrices[10];
	bool normalMatrixValid[10];
	u32 clearColour;
	u32 clearDepth;
	bool guInitialised;
	bool listOpen;
	bool displayEnabled;
	u32 currentPositionMatrix;
	u32 guPositionMatrix;
	bool guPositionMatrixValid;
	PspGxAttribute attributes[GX_VA_MAX_ATTR];
	// A contiguous descriptor shadow avoids gathering strided attributes on
	// every cached draw. GX descriptor setters keep both representations live.
	u8 attributeSources[GX_VA_MAX_ATTR];
	Mtx positionMatrices[10];
	Mtx textureMatrices[10];
	GXTexGenSrc texSource;
	GXTexGenType texType;
	u32 texMatrix;
	u16 copyLeft, copyTop, copyWidth, copyHeight, copyDestWidth, copyDestHeight;
	GXTexFmt copyFormat;
	u32 drawBufferOffset;
};

PspGxState sState;
GXFifoObj sFifo;
// Commands remain in the SDK's uncached direct list. CPU-generated vertices
// use a separate cached arena, published before the next GE stall update.
u32 sGxDisplayList[131072] __attribute__((aligned(64)));
alignas(64) u8 sTransientVertices[1536 * 1024];
static_assert(sizeof(sGxDisplayList)+sizeof(sTransientVertices) == 2*1024*1024, "Keep the previous GU memory budget");
u32 sTransientUsed, sTransientPublished;
u32 sMeshCacheBytes;
u32 sDebugFrameCount;
u32 sDebugDrawCalls;
u32 sDebugVertexCount;
u32 sDebugTexturedDrawCalls;
u32 sDebugTextureLoads;
u32 sDebugTextureFailures;
u32 sDebugListSplits;
u32 sDebugBatchedPrimitives;
u64 sMeshCacheEpoch = 1;
u32 sCachedDrawBatch;
u32 sMeshTimingSequence;
const u32 kMeshTimingInterval = 16;
void meshCacheGpuIdle() { ++sMeshCacheEpoch; sCachedDrawBatch = 0; sTransientUsed = sTransientPublished = 0; }

void publishTransientVertices()
{
	if (sTransientUsed == sTransientPublished) return;
	sceKernelDcacheWritebackRange(sTransientVertices + sTransientPublished, sTransientUsed - sTransientPublished);
	sTransientPublished = sTransientUsed;
}

int finishGuList() { publishTransientVertices(); return sceGuFinish(); }

template <u32 Count> void emitGuWords(const u32* commands)
{
#if defined(__mips__)
	u32* output = gu_list->current;
	for (u32 i = 0; i < Count; ++i) output[i] = commands[i];
	gu_list->current = output+Count;
#else
	for (u32 i = 0; i < Count; ++i) sceGuSendCommandi(commands[i] >> 24, commands[i] & 0x00ffffff);
#endif
}

struct FrameTimings {
	u32 start, frames;
	u64 presentWait, listWait, copyTime, draws, vertices, copies, splits;
	u64 kicks, culledVertices;
	u64 rasterChanges, rasterReuses;
	u64 meshTimingSamples;
	u64 modelMatrixUploads;
	u64 decodedVertices, skinnedVertices, fallbackLists, textureMisses, meshCacheHits, cachedVertices, meshCacheValidation;
	u64 textureFailures, textureMemoryEvictions, textureSyncs;
	u64 compressedTextureUploads, textureDecodedPixels;
	u64 secondaryTextureDraws, specularDraws;
	u64 transientBytes, transientArenaSplits, textureMeshReclaims;
	u64 meshMissAbsent, meshMissState, meshStoreFailures, meshEvictions;
	u64 texCoordRefreshes, texCoordRefreshVertices;
	u64 positionTexGenDraws, positionTexGenVertices;
	u64 uvTexGenDraws, uvTexGenVertices, cpuUvVertices[3];
	u64 normalTexGenDraws, normalTexGenVertices;
	u32 pacingBypasses;
	u64 meshMemoryEvictions;
	bool wroteHeader;
};
FrameTimings sTimings;

// Track actual GU state, including temporary movie state. GE state survives
// direct-list restarts; clears conservatively invalidate this shadow.
void setGuEnabled(int state, bool enabled)
{
	u32 mask = 1U << state;
	auto& raster = sState.raster;
	// The bootstrap also has an independent renderer that edits GU state.
	if (sState.guInitialised && (raster.knownEnables & mask) && bool(raster.enables & mask) == enabled) {
		++sTimings.rasterReuses;
		return;
	}
	raster.knownEnables |= mask;
	if (enabled) { raster.enables |= mask; sceGuEnable(state); }
	else { raster.enables &= ~mask; sceGuDisable(state); }
	++sTimings.rasterChanges;
}

template <u32 N> bool guValuesChanged(u32 (&saved)[N], const u32 (&values)[N], u32 mask)
{
	bool changed = !sState.guInitialised || !(sState.raster.knownValues & mask);
	for (u32 i = 0; i < N; ++i) if (saved[i] != values[i]) changed = true;
	if (!changed) { ++sTimings.rasterReuses; return false; }
	for (u32 i = 0; i < N; ++i) saved[i] = values[i];
	sState.raster.knownValues |= mask;
	++sTimings.rasterChanges;
	return true;
}

void setGuDepthMask(int value) {
	const u32 values[] = {u32(value)};
	if (guValuesChanged(sState.raster.depthMask, values, 1)) sceGuDepthMask(value);
}
void setGuDepthFunction(int value) {
	const u32 values[] = {u32(value)};
	if (guValuesChanged(sState.raster.depthFunction, values, 2)) sceGuDepthFunc(value);
}
void setGuFrontFace(int value) {
	const u32 values[] = {u32(value)};
	if (guValuesChanged(sState.raster.frontFace, values, 4)) sceGuFrontFace(value);
}
void setGuBlend(int op, int source, int destination, u32 sourceFix, u32 destinationFix) {
	const u32 values[] = {u32(op), u32(source), u32(destination), sourceFix, destinationFix};
	if (guValuesChanged(sState.raster.blend, values, 8)) sceGuBlendFunc(op, source, destination, sourceFix, destinationFix);
}
void setGuAlpha(int function, int reference, int mask) {
	const u32 values[] = {u32(function), u32(reference), u32(mask)};
	if (guValuesChanged(sState.raster.alpha, values, 16)) sceGuAlphaFunc(function, reference, mask);
}
void setGuPixelMask(u32 value) {
	const u32 values[] = {value};
	if (guValuesChanged(sState.raster.pixelMask, values, 32)) sceGuPixelMask(value);
}

void setGuTextureFunction(int function, int components) {
	const u32 values[] = {u32(function), u32(components)};
	if (guValuesChanged(sState.raster.textureFunction, values, 64)) sceGuTexFunc(function, components);
}
void setGuTextureEnvironment(u32 colour) {
	const u32 values[] = {colour};
	if (guValuesChanged(sState.raster.textureEnvironment, values, 128)) sceGuTexEnvColor(colour);
}

void setGuTextureMapping(int mode, int source) {
	const u32 values[] = {u32(mode), u32(source)};
	if (guValuesChanged(sState.raster.textureMapping, values, 256)) {
		sceGuTexMapMode(mode, 0, 0);
		sceGuTexProjMapMode(source);
	}
}
void setGuTextureGenerationMatrix(const Mtx matrix);
// Colour for geometry without vertex colours.
void setGuMaterialColour(u32 colour) {
	const u32 values[] = {colour};
	if (guValuesChanged(sState.raster.materialColour, values, 1024)) sceGuMaterial(GU_AMBIENT, colour);
}

#include "PspGxRamp.inl"

bool paletteMaterial()
{
	// Pellet/Posy base color is C0*(1-TEXC)+TEXC; the last stage
	// sources alpha from A0*KONST, independently of texture intensity.
	return sState.paletteColourBlend && sState.paletteFinalColour && sState.paletteFinalAlphaOp && sState.tevStageCount == 4
	    && (sState.registerAlphaStages & (1U << 3))
	    && sState.tevColourOp == GX_TEV_ADD && sState.tevColourBias == GX_TB_ZERO
	    && sState.tevColourScale == GX_CS_SCALE_1;
}

u32 palettePrimaryColour()
{
	const auto& colour = sState.tevColour0;
	u32 selector = sState.konstAlphaSelectors[3];
	u32 konstAlpha = 255;
	if (selector <= GX_TEV_KASEL_1_8) konstAlpha = MIN(255U, (8 - selector) * 32);
	else if (selector >= GX_TEV_KASEL_K0_R && selector <= GX_TEV_KASEL_K3_A) {
		const auto& konst = sState.konstColours[selector & 3];
		const u8 channels[] = {konst.r, konst.g, konst.b, konst.a};
		konstAlpha = channels[(selector - GX_TEV_KASEL_K0_R) / 4];
	}
	u32 alpha = MAX(0, MIN(255, colour.a * s32(konstAlpha) / 255));
	return GU_RGBA(MAX(0, MIN(255, colour.r)), MAX(0, MIN(255, colour.g)), MAX(0, MIN(255, colour.b)), alpha);
}

bool materialColourOverride() { return sState.materialPass || paletteMaterial() || rampMaterial(); }
u32 materialPrimaryColour()
{
	if (sState.materialPass) return sState.materialPassColour;
	return paletteMaterial() ? palettePrimaryColour() : rampPrimaryColour(sState.currentColour);
}

GXAttr meshUvAttribute() {
	return sState.texSource >= GX_TG_TEX0 && sState.texSource <= GX_TG_TEX7
	    ? GXAttr(GX_VA_TEX0 + sState.texSource - GX_TG_TEX0) : GX_VA_TEX0;
}
GXAttr meshUvMatrixAttribute() { return GXAttr(GX_VA_TEX0MTXIDX + sState.materialTexCoord); }
bool generatedMeshUv() {
	return sState.texSource == GX_TG_POS || sState.texSource == GX_TG_NRM
	    || (sState.texSource >= GX_TG_TEX0 && sState.texSource <= GX_TG_TEX7
	        && sState.texMatrix >= GX_TEXMTX0 && sState.texMatrix < GX_IDENTITY);
}

enum { MaterialAlpha = 1, MaterialAdd = 2, MaterialMultiply = 3, MaterialWhiten = 4 };

bool stageColour(const MaterialStage& stage, u8 a, u8 b, u8 c, u8 d)
{
	return stage.colour[0] == a && stage.colour[1] == b && stage.colour[2] == c && stage.colour[3] == d;
}

u8 secondaryTexturePass(const MaterialStage& stage)
{
	if (!stage.ordered || stage.texCoord >= 8 || stage.texMap >= 8 || !sState.textures[stage.texMap].valid
	    || stage.op != GX_TEV_ADD || stage.bias != GX_TB_ZERO || stage.scale != GX_CS_SCALE_1
	    || stage.output != GX_TEVPREV) return 0;
	if (stageColour(stage, GX_CC_CPREV, GX_CC_TEXC, GX_CC_TEXA, GX_CC_ZERO)) return MaterialAlpha;
	if (stageColour(stage, GX_CC_CPREV, GX_CC_ONE, GX_CC_TEXC, GX_CC_ZERO)) {
		const auto format = sState.textures[stage.texMap].object.format;
		// A grayscale intensity map can supply the interpolation factor to GU.
		if (format == GX_TF_I4 || format == GX_TF_I8) return MaterialWhiten;
	}
	if (stageColour(stage, GX_CC_ZERO, GX_CC_ONE, GX_CC_CPREV, GX_CC_TEXC)
	    || stageColour(stage, GX_CC_ZERO, GX_CC_RASC, GX_CC_CPREV, GX_CC_TEXC)
	    || stageColour(stage, GX_CC_ZERO, GX_CC_TEXC, GX_CC_ONE, GX_CC_CPREV)) return MaterialAdd;
	if (stageColour(stage, GX_CC_ZERO, GX_CC_TEXC, GX_CC_CPREV, GX_CC_ZERO)
	    || stageColour(stage, GX_CC_ZERO, GX_CC_CPREV, GX_CC_TEXC, GX_CC_ZERO)) return MaterialMultiply;
	return 0;
}

bool specularStage(const MaterialStage& stage)
{
	return sState.specularEnabled && sState.specularLightLoaded && stage.ordered
	    && (stage.channel == GX_COLOR1 || stage.channel == GX_COLOR1A1)
	    && stage.texMap == GX_TEXMAP_NULL && stage.op == GX_TEV_ADD && stage.bias == GX_TB_ZERO
	    && stage.scale == GX_CS_SCALE_1 && stage.output == GX_TEVPREV
	    && stageColour(stage, GX_CC_ZERO, GX_CC_CPREV, GX_CC_ONE, GX_CC_RASC);
}

// Small immutable lookup textures move the GX specular attenuation curve to
// the GE. Animated model/view normals only refresh UVs, not texture pixels.
struct SpecularLookup {
	alignas(16) u16 pixels[256 * 8];
	f32 attenuation[6];
	u64 gpuEpoch;
	bool valid;
};
SpecularLookup sSpecularLookups[8];

void bindMaterialTexture(const MaterialTexture& texture)
{
	GXTexObjPriv object = texture.object;
	GXLoadTexObj(reinterpret_cast<GXTexObj*>(&object), GX_TEXMAP0);
}

void restoreMaterialRaster(const GuRasterState& saved)
{
	for (u32 state = 0; state < 32; ++state)
		if (saved.knownEnables & (1U << state)) setGuEnabled(state, saved.enables & (1U << state));
	if (saved.knownValues & 1) setGuDepthMask(saved.depthMask[0]);
	if (saved.knownValues & 2) setGuDepthFunction(saved.depthFunction[0]);
	if (saved.knownValues & 8) setGuBlend(saved.blend[0], saved.blend[1], saved.blend[2], saved.blend[3], saved.blend[4]);
	if (saved.knownValues & 16) setGuAlpha(saved.alpha[0], saved.alpha[1], saved.alpha[2]);
	if (saved.knownValues & 32) setGuPixelMask(saved.pixelMask[0]);
	if (saved.knownValues & 64) setGuTextureFunction(saved.textureFunction[0], saved.textureFunction[1]);
	if (saved.knownValues & 128) setGuTextureEnvironment(saved.textureEnvironment[0]);
	if (saved.knownValues & 256) setGuTextureMapping(saved.textureMapping[0], saved.textureMapping[1]);
	if (saved.knownValues & 512) setGuTextureGenerationMatrix(saved.textureGenerationMatrix);
	if (saved.knownValues & 1024) setGuMaterialColour(saved.materialColour[0]);
}

void prepareMaterialOverlay(const GuRasterState& base, u8 pass)
{
	setGuDepthMask(GU_TRUE);
	if ((base.enables & (1U << GU_DEPTH_TEST)) && !base.depthMask[0]) setGuDepthFunction(GU_EQUAL);
	setGuEnabled(GU_BLEND, true);
	setGuEnabled(GU_ALPHA_TEST, false);
	setGuEnabled(GU_FOG, false);
	// An overlay contributes color, while the original material owns opacity.
	setGuPixelMask(base.pixelMask[0] | 0xff000000);
	if (pass == MaterialMultiply) setGuBlend(GU_ADD, GU_DST_COLOR, GU_FIX, 0, 0);
	else setGuBlend(GU_ADD, GU_SRC_ALPHA, pass == MaterialAdd ? GU_FIX : GU_ONE_MINUS_SRC_ALPHA, 0, 0xffffffff);
	sState.particleColourEnabled = sState.multiplyTevColour0 = false;
	sState.materialPass = pass;
}

u32 sPreviousMetrics[PikminPsp::PerformanceMetricCount];
u32 sPreviousMainCpu, sPreviousAudioCpu;

void snapshotPerformanceCounters()
{
	for (u32 i = 0; i < PikminPsp::PerformanceMetricCount; ++i)
		sPreviousMetrics[i] = PikminPsp::performanceCounter((PikminPsp::PerformanceMetric)i);
	sPreviousMainCpu = PikminPsp::performanceThreadMicroseconds(false);
	sPreviousAudioCpu = PikminPsp::performanceThreadMicroseconds(true);
}

void textureCacheUsage(u32& count, u32& bytes);
void recordFrameTimings()
{
	sTimings.draws += sDebugDrawCalls;
	sTimings.vertices += sDebugVertexCount;
#if !defined(PIKMIN_PSP_LOGS)
	// Regular builds never write to the Memory Stick for diagnostics.
	sTimings = {};
	return;
#endif
	if (++sTimings.frames < 120) return;
	u32 now = sceKernelGetSystemTimeLow();
	u32 elapsed = now - sTimings.start;
	u32 metrics[PikminPsp::PerformanceMetricCount];
	for (u32 i = 0; i < PikminPsp::PerformanceMetricCount; ++i)
		metrics[i] = PikminPsp::performanceCounter((PikminPsp::PerformanceMetric)i) - sPreviousMetrics[i];
	u32 mainCpu = PikminPsp::performanceThreadMicroseconds(false) - sPreviousMainCpu;
	u32 audioCpu = PikminPsp::performanceThreadMicroseconds(true) - sPreviousAudioCpu;
	char path[512];
	if (PikminPsp::resolvePath(path, sizeof(path), "performance.log")) {
		FILE* file = fopen(path, sTimings.wroteHeader ? "a" : "w");
		if (file) {
			if (!sTimings.wroteHeader) {
#if defined(PIKMIN_PSP_LTO)
				fputs("Build: main-CPU LTO; ME mixer/stream use ordinary objects.\n", file);
#else
				fputs("Build: standard (no LTO).\n", file);
#endif
				fputs("Averages over 120 frames. CPU columns are thread runtime; other times are overlapping wall-time scopes, not additive. Render includes mesh and texture work. Audio work includes lock/ME waits, excludes hardware output wait.\nmesh_ms and cache_validate_ms are estimates: one in 16 list calls is timed and scaled. The audio_*_ms stage columns sample one tick in eight.\nsubmitted_indices counts vertices sent to the GE; culled_vertices were rejected against the view first.\n", file);
			}
			fprintf(file, "frame=%u fps=%.2f frame_ms=%.2f present_wait_ms=%.2f list_wait_ms=%.2f copy_ms=%.2f draws=%.1f submitted_indices=%.1f copies=%.1f splits=%.1f\n",
			        (unsigned)sDebugFrameCount, elapsed ? 120000000.0 / elapsed : 0.0, elapsed / 120000.0,
			        sTimings.presentWait / 120000.0, sTimings.listWait / 120000.0, sTimings.copyTime / 120000.0,
			        sTimings.draws / 120.0, sTimings.vertices / 120.0, sTimings.copies / 120.0, sTimings.splits / 120.0);
			fprintf(file, "  main_cpu_ms=%.2f audio_cpu_ms=%.2f render_ms=%.2f mesh_ms=%.2f texture_ms=%.2f pacing_ms=%.2f audio_work_ms=%.2f audio_lock_ms=%.2f decoded_vertices=%.1f skinned_vertices=%.1f fallback_lists=%.1f texture_misses=%.1f mesh_cache_hits=%.1f cached_vertices=%.1f cache_validate_ms=%.2f\n",
			        mainCpu / 120000.0, audioCpu / 120000.0,
			        metrics[PikminPsp::PerformanceRender] / 120000.0, metrics[PikminPsp::PerformanceMesh] / 120000.0,
			        metrics[PikminPsp::PerformanceTexture] / 120000.0, metrics[PikminPsp::PerformancePacing] / 120000.0,
			        metrics[PikminPsp::PerformanceAudioWork] / 120000.0, metrics[PikminPsp::PerformanceAudioLock] / 120000.0,
			        sTimings.decodedVertices / 120.0, sTimings.skinnedVertices / 120.0,
			        sTimings.fallbackLists / 120.0, sTimings.textureMisses / 120.0,
			        sTimings.meshCacheHits / 120.0, sTimings.cachedVertices / 120.0, sTimings.meshCacheValidation / 120000.0);
			fprintf(file, "  audio_sequence_ms=%.2f audio_channels_ms=%.2f audio_stream_ms=%.2f audio_mix_ms=%.2f audio_me_wait_ms=%.2f audio_movie_ms=%.2f\n",
			        metrics[PikminPsp::PerformanceAudioSequence] / 120000.0,
			        metrics[PikminPsp::PerformanceAudioChannels] / 120000.0,
			        metrics[PikminPsp::PerformanceAudioStream] / 120000.0,
			        metrics[PikminPsp::PerformanceAudioMix] / 120000.0,
			        metrics[PikminPsp::PerformanceAudioMeWait] / 120000.0,
			        metrics[PikminPsp::PerformanceAudioMovie] / 120000.0);
			fprintf(file, "  gpu_kicks=%.1f culled_vertices=%.1f mesh_cache_bytes=%u\n",
			        sTimings.kicks / 120.0, sTimings.culledVertices / 120.0, sMeshCacheBytes);
			fprintf(file, "  gpu_state_changes=%.1f gpu_state_reuses=%.1f\n",
			        sTimings.rasterChanges / 120.0, sTimings.rasterReuses / 120.0);
			fprintf(file, "  mesh_timing_samples=%.1f mesh_timing_interval=%u\n",
			        sTimings.meshTimingSamples / 120.0, kMeshTimingInterval);
			fprintf(file, "  gpu_model_uploads=%.1f\n", sTimings.modelMatrixUploads / 120.0);
			fprintf(file, "  mesh_uv_refreshes=%.1f mesh_uv_vertices=%.1f\n",
			        sTimings.texCoordRefreshes / 120.0, sTimings.texCoordRefreshVertices / 120.0);
			fprintf(file, "  gpu_position_texgen_draws=%.1f gpu_position_texgen_vertices=%.1f\n",
			        sTimings.positionTexGenDraws / 120.0, sTimings.positionTexGenVertices / 120.0);
			fprintf(file, "  gpu_uv_texgen_draws=%.1f gpu_uv_texgen_vertices=%.1f cpu_uv_position_vertices=%.1f cpu_uv_normal_vertices=%.1f cpu_uv_texture_vertices=%.1f\n",
			        sTimings.uvTexGenDraws / 120.0, sTimings.uvTexGenVertices / 120.0,
			        sTimings.cpuUvVertices[0] / 120.0, sTimings.cpuUvVertices[1] / 120.0, sTimings.cpuUvVertices[2] / 120.0);
			fprintf(file, "  gpu_normal_texgen_draws=%.1f gpu_normal_texgen_vertices=%.1f\n",
			        sTimings.normalTexGenDraws / 120.0, sTimings.normalTexGenVertices / 120.0);
			fprintf(file, "  pacing_bypass_frames=%u\n", sTimings.pacingBypasses);
			fprintf(file, "  mesh_memory_evictions=%.1f\n", sTimings.meshMemoryEvictions / 120.0);
			u32 residentTextures, textureBytes;
			textureCacheUsage(residentTextures, textureBytes);
			fprintf(file, "  texture_failures=%.1f texture_memory_evictions=%.1f texture_syncs=%.1f texture_cache_bytes=%u texture_cache_entries=%u\n",
			        sTimings.textureFailures / 120.0, sTimings.textureMemoryEvictions / 120.0,
			        sTimings.textureSyncs / 120.0, textureBytes, residentTextures);
			fprintf(file, "  texture_compressed_uploads=%.1f texture_decoded_pixels=%.1f\n",
			        sTimings.compressedTextureUploads / 120.0, sTimings.textureDecodedPixels / 120.0);
			fprintf(file, "  secondary_texture_draws=%.1f specular_draws=%.1f\n",
			        sTimings.secondaryTextureDraws / 120.0, sTimings.specularDraws / 120.0);
			fprintf(file, "  transient_vertex_bytes=%.1f transient_arena_splits=%.1f\n",
			        sTimings.transientBytes / 120.0, sTimings.transientArenaSplits / 120.0);
			fprintf(file, "  texture_mesh_reclaims=%.1f gu_command_capacity=%u transient_vertex_capacity=%u\n",
			        sTimings.textureMeshReclaims / 120.0, unsigned(sizeof(sGxDisplayList)), unsigned(sizeof(sTransientVertices)));
			fprintf(file, "  movie_decode_ms=%.2f movie_convert_ms=%.2f movie_publish_ms=%.2f\n",
			        metrics[PikminPsp::PerformanceMovieDecode] / 120000.0,
			        metrics[PikminPsp::PerformanceMovieConvert] / 120000.0,
			        metrics[PikminPsp::PerformanceMoviePublish] / 120000.0);
			fprintf(file, "  mesh_miss_absent=%.1f mesh_miss_state=%.1f mesh_store_failures=%.1f mesh_evictions=%.1f\n",
			        sTimings.meshMissAbsent / 120.0, sTimings.meshMissState / 120.0,
			        sTimings.meshStoreFailures / 120.0, sTimings.meshEvictions / 120.0);
			fclose(file);
			sTimings.wroteHeader = true;
		}
	}
	bool wroteHeader = sTimings.wroteHeader;
	sTimings = {};
	sTimings.wroteHeader = wroteHeader;
	// Exclude the occasional log write itself from the next timing window.
	snapshotPerformanceCounters();
	sTimings.start = sceKernelGetSystemTimeLow();
}

const int kBufferWidth  = 512;
const int kScreenWidth  = 480;
const int kScreenHeight = 272;
const int kFrameBytes   = kBufferWidth * kScreenHeight * 4;
const int kDepthBytes   = kBufferWidth * kScreenHeight * 2;
static_assert(kFrameBytes * 3 + kDepthBytes <= 2 * 1024 * 1024, "PSP color/depth buffers must fit in 2 MiB VRAM");
void* sSpareFrameBuffer;
u32 sPresentationRetrace;
u32 sPresentationInterval = 1;

void swapTripleBuffers(void** display, void** render)
{
	void* finished = *render;
	*render = sSpareFrameBuffer;
	sSpareFrameBuffer = *display;
	*display = finished;
}
const f32 kTextureLevelBias = -0.5f;
const u32 kTextureCacheLimit = 8 * 1024 * 1024;
const u32 kDisplayListCommandReserve = 4096;

u16 rgbaTo4444(u8 red, u8 green, u8 blue, u8 alpha)
{
	return ((u16)(alpha >> 4) << 12) | ((u16)(blue >> 4) << 8) | ((u16)(green >> 4) << 4) | (red >> 4);
}

u8 expand4(u32 value) { return (u8)((value << 4) | value); }
u8 expand5(u32 value) { return (u8)((value << 3) | (value >> 2)); }
u8 expand6(u32 value) { return (u8)((value << 2) | (value >> 4)); }
u8 expand3(u32 value) { return (u8)((value << 5) | (value << 2) | (value >> 1)); }

u32 decodeRgb565(u16 texel)
{
	u8 red = expand5((texel >> 11) & 0x1f);
	u8 green = expand6((texel >> 5) & 0x3f);
	u8 blue = expand5(texel & 0x1f);
	return GU_RGBA(red, green, blue, 255);
}

void decodeCmprPalette(const u8* compressed, u32 (&palette)[4])
{
	u16 colour0 = ((u16)compressed[0] << 8) | compressed[1];
	u16 colour1 = ((u16)compressed[2] << 8) | compressed[3];
	palette[0] = decodeRgb565(colour0); palette[1] = decodeRgb565(colour1);
	u8 r0 = palette[0] & 0xff, g0 = (palette[0] >> 8) & 0xff, b0 = (palette[0] >> 16) & 0xff;
	u8 r1 = palette[1] & 0xff, g1 = (palette[1] >> 8) & 0xff, b1 = (palette[1] >> 16) & 0xff;
	if (colour0 > colour1) {
		palette[2] = GU_RGBA((2*r0+r1)/3, (2*g0+g1)/3, (2*b0+b1)/3, 255);
		palette[3] = GU_RGBA((r0+2*r1)/3, (g0+2*g1)/3, (b0+2*b1)/3, 255);
	} else {
		palette[2] = GU_RGBA((r0+r1)/2, (g0+g1)/2, (b0+b1)/2, 255);
		palette[3] = 0;
	}
}

u32 decodeTexturePixel(const u8* source, u32 width, GXTexFmt format, u32 x, u32 y)
{
	u32 red = 255;
	u32 green = 255;
	u32 blue = 255;
	u32 alpha = 255;
	switch (format) {
	case GX_TF_I4:
	{
		u32 block = ((y / 8) * ((width + 7) / 8) + x / 8) * 32;
		u8 packed = source[block + (y & 7) * 4 + (x & 7) / 2];
		red = green = blue = alpha = expand4((x & 1) ? packed & 0xf : packed >> 4);
		break;
	}
	case GX_TF_I8:
	case GX_TF_IA4:
	{
		u32 block = ((y / 4) * ((width + 7) / 8) + x / 8) * 32;
		u8 texel = source[block + (y & 3) * 8 + (x & 7)];
		if (format == GX_TF_I8) {
			red = green = blue = alpha = texel;
		} else {
			alpha = expand4(texel >> 4);
			red = green = blue = expand4(texel & 0xf);
		}
		break;
	}
	case GX_TF_IA8:
	case GX_TF_RGB565:
	case GX_TF_RGB5A3:
	{
		u32 block = ((y / 4) * ((width + 3) / 4) + x / 4) * 32;
		const u8* texel = source + block + ((y & 3) * 4 + (x & 3)) * 2;
		u16 packed = ((u16)texel[0] << 8) | texel[1];
		if (format == GX_TF_IA8) {
			alpha = texel[0];
			red = green = blue = texel[1];
		} else if (format == GX_TF_RGB565) {
			return decodeRgb565(packed);
		} else if (packed & 0x8000) {
			red = expand5((packed >> 10) & 0x1f);
			green = expand5((packed >> 5) & 0x1f);
			blue = expand5(packed & 0x1f);
		} else {
			alpha = expand3((packed >> 12) & 7);
			red = expand4((packed >> 8) & 0xf);
			green = expand4((packed >> 4) & 0xf);
			blue = expand4(packed & 0xf);
		}
		break;
	}
	case GX_TF_RGBA8:
	{
		u32 block = ((y / 4) * ((width + 3) / 4) + x / 4) * 64;
		u32 pixel = ((y & 3) * 4 + (x & 3)) * 2;
		alpha = source[block + pixel];
		red = source[block + pixel + 1];
		green = source[block + 32 + pixel];
		blue = source[block + 32 + pixel + 1];
		break;
	}
	case GX_TF_CMPR:
	{
		u32 block = ((y / 8) * ((width + 7) / 8) + x / 8) * 32;
		u32 subBlock = ((y & 7) / 4) * 2 + (x & 7) / 4;
		const u8* compressed = source + block + subBlock * 8;
		u32 palette[4];
		decodeCmprPalette(compressed, palette);
		u8 selectors = compressed[4 + (y & 3)];
		return palette[(selectors >> (6 - (x & 3) * 2)) & 3];
	}
	default:
		return GU_RGBA(255, 0, 255, 255);
	}
	return GU_RGBA(red, green, blue, alpha);
}

u16 nextPowerOfTwo(u16 value)
{
	u16 result = 1;
	while (result < value && result < 512) result <<= 1;
	return result;
}

#include "PspGxTexture.inl"

PspGxVertex* currentVertex()
{
	if (!sState.inPrimitive || !sState.vertices || sState.vertexCount == 0) {
		return nullptr;
	}
	return &sState.vertices[sState.vertexCount - 1];
}

int guPrimitive(GXPrimitive primitive)
{
	switch (primitive) {
	case GX_POINTS:        return GU_POINTS;
	case GX_LINES:         return GU_LINES;
	case GX_LINESTRIP:     return GU_LINE_STRIP;
	case GX_TRIANGLES:     return GU_TRIANGLES;
	case GX_TRIANGLESTRIP: return GU_TRIANGLE_STRIP;
	case GX_TRIANGLEFAN:   return GU_TRIANGLE_FAN;
	default:               return GU_TRIANGLES;
	}
}

int guCompare(GXCompare compare)
{
	static const int functions[] = { GU_NEVER, GU_LESS, GU_EQUAL, GU_LEQUAL, GU_GREATER, GU_NOTEQUAL, GU_GEQUAL, GU_ALWAYS };
	return functions[(u32)compare < ARRAY_SIZE(functions) ? compare : GX_ALWAYS];
}

int guDepthCompare(GXCompare compare)
{
	// The PSP renderer uses the conventional reversed GU depth range
	// (near = 0xffff, far = 0).  GX uses the opposite ordering, so preserve
	// GX's comparison semantics by reversing all ordered depth comparisons.
	static const int functions[] = { GU_NEVER, GU_GREATER, GU_EQUAL, GU_GEQUAL, GU_LESS, GU_NOTEQUAL, GU_LEQUAL, GU_ALWAYS };
	return functions[(u32)compare < ARRAY_SIZE(functions) ? compare : GX_ALWAYS];
}

u16 readBig16(const u8*& input)
{
	u16 value = ((u16)input[0] << 8) | input[1];
	input += 2;
	return value;
}

u32 readBig32(const u8*& input)
{
	u32 value = ((u32)input[0] << 24) | ((u32)input[1] << 16) | ((u32)input[2] << 8) | input[3];
	input += 4;
	return value;
}

void transformPosition(u8 matrixIndex, f32& x, f32& y, f32& z)
{
	const Mtx& matrix = sState.positionMatrices[MIN((u32)(matrixIndex / 3), 9U)];
	f32 outputX = matrix[0][0] * x + matrix[0][1] * y + matrix[0][2] * z + matrix[0][3];
	f32 outputY = matrix[1][0] * x + matrix[1][1] * y + matrix[1][2] * z + matrix[1][3];
	f32 outputZ = matrix[2][0] * x + matrix[2][1] * y + matrix[2][2] * z + matrix[2][3];
	x = outputX;
	y = outputY;
	z = outputZ;
}

// The Onion's animated body uses C0 * raster colour, followed by an
// additive specular channel. Keep the tint even while specular is approximate.
// Build channel lookup tables only when the tint or scale changes. The same
// material is used by every vertex in a draw, so divisions belong here.
u8 sMaterialTintTable[3][256];
GXColorS10 sCachedMaterialTint;
GXTevScale sCachedMaterialScale;
bool sMaterialTintValid;

bool prepareMaterialTint()
{
	if (!sState.multiplyTevColour0 || sState.tevColourOp != GX_TEV_ADD || sState.tevColourBias != GX_TB_ZERO) return false;
	const GXColorS10& tint = sState.tevColour0;
	if (!sMaterialTintValid || tint.r != sCachedMaterialTint.r || tint.g != sCachedMaterialTint.g
	    || tint.b != sCachedMaterialTint.b || sState.tevColourScale != sCachedMaterialScale) {
		const s16 components[3] = {tint.r, tint.g, tint.b};
		for (u32 component = 0; component < 3; ++component) {
			for (u32 input = 0; input < 256; ++input) {
				s32 value = (s32)input * components[component];
				if (sState.tevColourScale == GX_CS_DIVIDE_2) value /= 2;
				else value *= 1 << (u32)sState.tevColourScale;
				value /= 255;
				sMaterialTintTable[component][input] = MAX(0, MIN(255, value));
			}
		}
		sCachedMaterialTint = tint;
		sCachedMaterialScale = sState.tevColourScale;
		sMaterialTintValid = true;
	}
	return true;
}

u32 materialTint(u32 colour)
{
	return (colour & 0xff000000) | sMaterialTintTable[0][colour & 255]
	    | ((u32)sMaterialTintTable[1][(colour >> 8) & 255] << 8)
	    | ((u32)sMaterialTintTable[2][(colour >> 16) & 255] << 16);
}

void generateTexCoord(PspGxVertex& vertex, f32 x, f32 y, f32 z, GXTexGenSrc source = GX_TG_POS,
                      u32 matrix = ~0U)
{
	if (sState.texSource != source) return;
	if (matrix == ~0U) matrix = sState.texMatrix;
	if (matrix < GX_TEXMTX0 || matrix >= GX_IDENTITY) return;
	// DGX builds the reflection matrix from the model/view rotation and a
	// half-texture offset. Normals here are native-endian model-space values;
	// applying the position matrix as well would transform them twice.
	const Mtx& m = sState.textureMatrices[(matrix - GX_TEXMTX0) / 3];
	vertex.u = m[0][0]*x + m[0][1]*y + m[0][2]*z + m[0][3];
	vertex.v = m[1][0]*x + m[1][1]*y + m[1][2]*z + m[1][3];
	if (sState.texType == GX_TG_MTX3X4) {
		f32 q = m[2][0]*x + m[2][1]*y + m[2][2]*z + m[2][3];
		if (fabsf(q) > 1e-8f) { vertex.u /= q; vertex.v /= q; }
	}
}

void consumeIndex(const u8*& input, GXAttrType source, u32& index)
{
	if (source == GX_INDEX8) {
		index = *input++;
	} else if (source == GX_INDEX16) {
		index = readBig16(input);
	}
}

void decodeMeshVertex(const u8*& input)
{
	u8 matrixIndex = sState.currentPositionMatrix * 3;
	u32 textureMatrix = sState.texMatrix;
	for (u32 attribute = GX_VA_PNMTXIDX; attribute <= GX_VA_TEX7MTXIDX; ++attribute) {
		PspGxAttribute& state = sState.attributes[attribute];
		if (state.source == GX_DIRECT) {
			u8 value = *input++;
			if (attribute == GX_VA_PNMTXIDX) matrixIndex = value;
			if (attribute == (u32)meshUvMatrixAttribute()) textureMatrix = value;
		} else if (state.source != GX_NONE) {
			u32 ignored = 0;
			consumeIndex(input, state.source, ignored);
		}
	}
	if (sState.normalTextureByPosition) textureMatrix = sState.texMatrix + matrixIndex/3*3;

	PspGxAttribute& position = sState.attributes[GX_VA_POS];
	u32 positionIndex = 0;
	consumeIndex(input, position.source, positionIndex);
	if (position.source == GX_NONE || !position.array) return;
	const f32* sourcePosition = reinterpret_cast<const f32*>(position.array + positionIndex * position.stride);
	f32 x = sourcePosition[0];
	f32 y = sourcePosition[1];
	f32 z = position.count == GX_POS_XY ? 0.0f : sourcePosition[2];
	f32 modelX = x, modelY = y, modelZ = z;
	transformPosition(matrixIndex, x, y, z);
	PspGXPosition3f32(x, y, z);

	PspGxAttribute& normal = sState.attributes[GX_VA_NRM];
	PspGxAttribute& nbt = sState.attributes[GX_VA_NBT];
	u32 ignored = 0;
	consumeIndex(input, normal.source, ignored);
	consumeIndex(input, nbt.source, ignored);
	const PspGxAttribute& normalData = nbt.source != GX_NONE ? nbt : normal;
	if (normalData.source != GX_NONE && normalData.array && normalData.componentType == GX_F32) {
		const f32* n = reinterpret_cast<const f32*>(normalData.array + ignored * normalData.stride);
		PspGxVertex* vertex = currentVertex();
		if (vertex) generateTexCoord(*vertex, n[0], n[1], n[2], GX_TG_NRM, textureMatrix);
	}

	for (u32 attribute = GX_VA_CLR0; attribute <= GX_VA_CLR1; ++attribute) {
		PspGxAttribute& colour = sState.attributes[attribute];
		if (colour.source == GX_NONE) continue;
		u32 colourIndex = 0;
		consumeIndex(input, colour.source, colourIndex);
		if (attribute == GX_VA_CLR0 && colour.array) {
			const u8* rgba = colour.array + colourIndex * colour.stride;
			PspGXColor4u8(rgba[0], rgba[1], rgba[2], rgba[3]);
		}
	}

	for (u32 attribute = GX_VA_TEX0; attribute <= GX_VA_TEX7; ++attribute) {
		PspGxAttribute& texture = sState.attributes[attribute];
		if (texture.source == GX_NONE) continue;
		u32 textureIndex = 0;
		consumeIndex(input, texture.source, textureIndex);
		if (attribute == (u32)meshUvAttribute() && texture.array) {
			const f32* uv = reinterpret_cast<const f32*>(texture.array + textureIndex * texture.stride);
			PspGXTexCoord2f32(uv[0], texture.count == GX_TEX_S ? 0.0f : uv[1]);
		}
	}
	PspGxVertex* out = currentVertex();
	if (out) {
		generateTexCoord(*out, modelX, modelY, modelZ, GX_TG_POS, textureMatrix);
		if (sState.texSource >= GX_TG_TEX0 && sState.texSource <= GX_TG_TEX7)
			generateTexCoord(*out, out->u, out->v, 0, sState.texSource, textureMatrix);
	}
}

int guBlendFactor(GXBlendFactor factor)
{
	switch (factor) {
	case GX_BL_ZERO:        return GU_FIX;
	case GX_BL_ONE:         return GU_FIX;
	case GX_BL_SRCCOL:      return GU_SRC_COLOR;
	case GX_BL_INVSRCCOL:   return GU_ONE_MINUS_SRC_COLOR;
	case GX_BL_SRCALPHA:    return GU_SRC_ALPHA;
	case GX_BL_INVSRCALPHA: return GU_ONE_MINUS_SRC_ALPHA;
	case GX_BL_DSTALPHA:    return GU_DST_ALPHA;
	case GX_BL_INVDSTALPHA: return GU_ONE_MINUS_DST_ALPHA;
	default:                return GU_SRC_ALPHA;
	}
}

ScePspFMatrix4 projectionMatrix(const Mtx44 source)
{
	ScePspFMatrix4 result;
	f32* output = reinterpret_cast<f32*>(&result);
	for (int column = 0; column < 4; column++) {
		for (int row = 0; row < 4; row++) {
			output[column * 4 + row] = source[row][column];
		}
	}
	return result;
}

ScePspFMatrix4 positionMatrix(const Mtx source)
{
	ScePspFMatrix4 result;
	f32* output = reinterpret_cast<f32*>(&result);
	memset(output, 0, sizeof(result));
	for (int column = 0; column < 4; column++) {
		for (int row = 0; row < 3; row++) {
			output[column * 4 + row] = source[row][column];
		}
	}
	output[15] = 1.0f;
	return result;
}

ScePspFMatrix4 identityMatrix()
{
	ScePspFMatrix4 result;
	f32* output = reinterpret_cast<f32*>(&result);
	memset(output, 0, sizeof(result));
	output[0] = output[5] = output[10] = output[15] = 1.0f;
	return result;
}

void setGuTextureGenerationMatrix(const Mtx matrix)
{
	if (sState.guInitialised && (sState.raster.knownValues & 512)
	    && !memcmp(sState.raster.textureGenerationMatrix, matrix, sizeof(Mtx))) {
		++sTimings.rasterReuses;
		return;
	}
	memcpy(sState.raster.textureGenerationMatrix, matrix, sizeof(Mtx));
	sState.raster.knownValues |= 512;
	++sTimings.rasterChanges;
	ScePspFMatrix4 converted = positionMatrix(matrix);
	sceGuSetMatrix(GU_TEXTURE, &converted);
}

bool affineTextureGenerator(u32 selector)
{
	if (selector < GX_TEXMTX0 || selector >= GX_IDENTITY) return false;
	if (sState.texType == GX_TG_MTX2X4) return true;
	if (sState.texType != GX_TG_MTX3X4) return false;
	const Mtx& m = sState.textureMatrices[(selector - GX_TEXMTX0) / 3];
	// The CPU skips division for zero q. GE divides by q, so both affine
	// cases use a constant one. Genuine projective/selected/bone UVs retain
	// their CPU path, including its per-vertex zero-q behavior.
	return m[2][0] == 0 && m[2][1] == 0 && m[2][2] == 0
	    && (m[2][3] == 1 || fabsf(m[2][3]) <= 1e-8f);
}

bool hardwarePositionTexGen(bool skinned)
{
	return !skinned && sState.transform3D && sState.textureEnabled && sState.texSource == GX_TG_POS
	    && !sState.normalTextureByPosition && sState.attributes[meshUvMatrixAttribute()].source == GX_NONE
	    && affineTextureGenerator(sState.texMatrix);
}

bool hardwareUvTexGen()
{
	// UV projection consumes the original UV attribute, unaffected by bones.
	// It is safe to retain raw UVs even with texturing temporarily disabled.
	return sState.transform3D && sState.texSource >= GX_TG_TEX0 && sState.texSource <= GX_TG_TEX7
	    && !sState.normalTextureByPosition && sState.attributes[meshUvMatrixAttribute()].source == GX_NONE
	    && affineTextureGenerator(sState.texMatrix);
}

u32 normalTextureSelector(u32 rigidMatrix)
{
	return sState.texMatrix + (sState.normalTextureByPosition ? rigidMatrix * 3 : 0);
}

bool hardwareNormalTexGen(bool skinned, u32 rigidMatrix)
{
	const auto& normal = sState.attributes[sState.attributes[GX_VA_NBT].source != GX_NONE ? GX_VA_NBT : GX_VA_NRM];
	return !skinned && sState.transform3D && sState.textureEnabled && sState.texSource == GX_TG_NRM
	    && sState.attributes[meshUvMatrixAttribute()].source == GX_NONE
	    && normal.source != GX_NONE && normal.array && normal.componentType == GX_F32
	    && affineTextureGenerator(normalTextureSelector(rigidMatrix));
}

#include "PspGxLighting.inl"

// Select texture state shared by every kind of draw. textureProjection is the
// GU_TEXTURE_MATRIX source, or negative when vertices carry final UVs.
void prepareSubmission(int textureProjection, const Mtx textureMatrix, const LitProgram* lit = nullptr)
{
	++sDebugDrawCalls;
	if (sState.textureEnabled) ++sDebugTexturedDrawCalls;
	if (sState.textureEnabled && sBoundTexture) sBoundTexture->gpuEpoch = sMeshCacheEpoch;
	if (!lit) setGuEnabled(GU_LIGHTING, false);
	if (!sState.materialPass) bindLitTexture(lit);
	setGuEnabled(GU_TEXTURE_2D, sState.textureEnabled && (!lit || lit->textured || lit->textureAlpha) && !REMOTE_FLAG(16));
	setGuTextureMapping(textureProjection >= 0 ? GU_TEXTURE_MATRIX : GU_TEXTURE_COORDS,
	                    textureProjection >= 0 ? textureProjection : GU_POSITION);
	if (textureProjection >= 0) setGuTextureGenerationMatrix(textureMatrix);
	if (lit) {
		setGuTextureFunction(lit->blend ? GU_TFX_BLEND : GU_TFX_MODULATE, lit->textureAlpha ? GU_TCC_RGBA : GU_TCC_RGB);
		if (lit->blend) setGuTextureEnvironment(lit->environment);
	} else if (sState.textureEnabled) {
		const bool palette = !sState.materialPass && paletteMaterial();
		const bool ramp = !palette && rampMaterial();
		const bool opaqueTexels = palette || (ramp && !sTevRamp.textureAlpha)
		    || sState.materialPass == MaterialAdd || sState.materialPass == MaterialMultiply;
		setGuTextureFunction(palette || ramp ? GU_TFX_BLEND : GU_TFX_MODULATE, opaqueTexels ? GU_TCC_RGB : GU_TCC_RGBA);
		if (palette || ramp) setGuTextureEnvironment(palette ? 0x00ffffff : sTevRamp.high & 0x00ffffff);
	}
	if (REMOTE_FLAG(8)) sceGuScissor(0, 0, 8, 8);
}

// Every GE stall-address update is a syscall. Publish queued commands once
// per sixteen draws; finishing the list publishes whatever remains.
void finishSubmission(u32 vertexCount)
{
	sDebugVertexCount += vertexCount;
	if ((sCachedDrawBatch++ & 15) || REMOTE_FLAG(1)) return;
	publishTransientVertices();
	++sTimings.kicks;
#if defined(__mips__)
	sceGeListUpdateStallAddr(ge_list_executed[0], gu_list->current);
#else
	sceGeListUpdateStallAddr(0, nullptr);
#endif
}

// Immediate geometry: transient vertices with their own colours and UVs.
void submitVertices(const PspGxVertex* vertices, u32 count, int primitive)
{
	if (!vertices || count == 0) return;
	prepareSubmission(-1, nullptr);
	if (!REMOTE_FLAG(2)) {
		const uintptr_t address = reinterpret_cast<uintptr_t>(vertices);
		const u32 commands[4] = {
			u32(0x12000000 | GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | (sState.transform3D ? GU_TRANSFORM_3D : GU_TRANSFORM_2D)),
			u32(0x10000000 | ((address >> 8) & 0x000f0000)), u32(0x01000000 | (address & 0x00ffffff)), u32(0x04000000 | primitive << 16 | count),
		};
		emitGuWords<4>(commands);
	}
	finishSubmission(count);
}

void reserveDisplayListMemory(u32 byteCount)
{
	if (!sState.listOpen) return;
	u32 allocationSize = (byteCount + 3) & ~3U;
	u32 requiredSize = allocationSize + 8 + kDisplayListCommandReserve;
	if ((u32)sceGuCheckList() + requiredSize <= sizeof(sGxDisplayList)) return;

	// GE state and frame/depth buffers persist across direct lists.  Waiting
	// here also makes it safe for later transient allocations to reuse the
	// beginning of the list without clobbering vertices still in flight.
	u32 waitStart = sceKernelGetSystemTimeLow();
	finishGuList();
	sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);
	meshCacheGpuIdle();
	sTimings.listWait += (u32)(sceKernelGetSystemTimeLow() - waitStart);
	++sTimings.splits;
	sceGuStart(GU_DIRECT, sGxDisplayList);
	if (sDebugListSplits < 12) {
		OSReport("Pikmin PSP GX: continued frame in a fresh GU list (%u-byte vertex request)\n", byteCount);
	}
	++sDebugListSplits;
}

void* allocateTransientVertices(u32 bytes)
{
	if (bytes > sizeof(sTransientVertices)) return nullptr;
	// Each allocation owns full cache lines: subsequent writes cannot dirty
	// a line already published to an in-flight GE draw.
	const u32 alignedBytes = (bytes + 63) & ~63U;
	reserveDisplayListMemory(0);
	if (sTransientUsed + alignedBytes > sizeof(sTransientVertices)) {
		u32 start = sceKernelGetSystemTimeLow();
		finishGuList(); sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);
		meshCacheGpuIdle();
		sTimings.listWait += u32(sceKernelGetSystemTimeLow() - start);
		++sTimings.splits; ++sTimings.transientArenaSplits;
		sceGuStart(GU_DIRECT, sGxDisplayList);
	}
	void* result = sTransientVertices + sTransientUsed;
	sTransientUsed += alignedBytes;
	sTimings.transientBytes += bytes;
	return result;
}

void modelMatrixCommands(const Mtx matrix, u32 (&commands)[13])
{
	commands[0] = 0x3a000000;
	for (u32 column = 0; column < 4; ++column) for (u32 row = 0; row < 3; ++row) {
		u32 bits; memcpy(&bits,&matrix[row][column],sizeof(bits));
		commands[1+column*3+row] = 0x3b000000 | (bits >> 8);
	}
}

void loadGuPositionMatrix(u32 index)
{
	index = MIN(index, 9U);
	if (sState.guPositionMatrixValid && sState.guPositionMatrix == index) return;
	// Draws are submitted with sceGuDrawArray, not sceGumDrawArray.  Send the
	// matrix directly to the GE rather than only updating GUM's software stack.
#if defined(__mips__)
	u32 commands[13]; modelMatrixCommands(sState.positionMatrices[index],commands);
	emitGuWords<13>(commands);
#else
	ScePspFMatrix4 converted = positionMatrix(sState.positionMatrices[index]);
	sceGuSetMatrix(GU_MODEL, &converted);
#endif
	++sTimings.modelMatrixUploads;
	sState.guPositionMatrix = index;
	sState.guPositionMatrixValid = true;
}

// Bones and pretransformed vertices already contain the model/view transform.
const u32 kIdentityMatrix = 10;
void loadGuIdentityMatrix()
{
	if (sState.guPositionMatrixValid && sState.guPositionMatrix == kIdentityMatrix) return;
	ScePspFMatrix4 identity = identityMatrix();
	sceGuSetMatrix(GU_MODEL, &identity);
	++sTimings.modelMatrixUploads;
	sState.guPositionMatrix = kIdentityMatrix;
	sState.guPositionMatrixValid = true;
}

struct MeshLayout {
	u32 stride;
	s32 offset[GX_VA_MAX_ATTR];
};

bool meshLayout(MeshLayout& layout)
{
	layout.stride = 0;
	for (u32 i = 0; i < GX_VA_MAX_ATTR; ++i) layout.offset[i] = -1;
	for (u32 i = GX_VA_PNMTXIDX; i <= GX_VA_TEX7; ++i) {
		// NBT replaces the normal in the FIFO, despite its separate API enum.
		u32 attr = i == GX_VA_NRM && sState.attributes[GX_VA_NBT].source != GX_NONE ? (u32)GX_VA_NBT : i;
		const PspGxAttribute& state = sState.attributes[attr];
		if (state.source == GX_NONE) continue;
		layout.offset[attr] = layout.stride;
		if (i <= GX_VA_TEX7MTXIDX && state.source == GX_DIRECT) ++layout.stride;
		else if (state.source == GX_INDEX8) ++layout.stride;
		else if (state.source == GX_INDEX16) layout.stride += 2;
		else return false;
	}
	const PspGxAttribute& pos = sState.attributes[GX_VA_POS];
	const PspGxAttribute& col = sState.attributes[GX_VA_CLR0];
	const PspGxAttribute& uv = sState.attributes[meshUvAttribute()];
	return layout.offset[GX_VA_POS] >= 0 && pos.array && pos.componentType == GX_F32
	    && (col.source == GX_NONE || (col.array && col.componentType == GX_RGBA8))
	    && (uv.source == GX_NONE || (uv.array && uv.componentType == GX_F32));
}

u32 meshIndex(const u8* vertex, const MeshLayout& layout, GXAttr attr)
{
	const u8* input = vertex + layout.offset[attr];
	return sState.attributes[attr].source == GX_INDEX16 ? ((u32)input[0] << 8) | input[1] : input[0];
}

u32 triangleIndexCount(u8 primitive, u32 vertices)
{
	switch (primitive) {
	case GX_TRIANGLES: return vertices % 3 == 0 ? vertices : 0;
	case GX_QUADS: return vertices % 4 == 0 ? vertices / 4 * 6 : 0;
	case GX_TRIANGLESTRIP:
	case GX_TRIANGLEFAN: return vertices >= 3 ? (vertices - 2) * 3 : 0;
	default: return 0;
	}
}

u32 meshMatrixIndex(const u8* vertex, const MeshLayout& layout)
{
	return layout.offset[GX_VA_PNMTXIDX] < 0 ? sState.currentPositionMatrix
	    : MIN(meshIndex(vertex, layout, GX_VA_PNMTXIDX) / 3, 9U);
}

// Equality only: unlike memcmp, no byte ordering result is needed. PSP libc
// compares an entire buffer bytewise if either input starts unaligned.
struct __attribute__((packed, may_alias)) MeshUnalignedWord { unsigned int value; };
struct __attribute__((may_alias)) MeshAlignedWord { unsigned int value; };

template <typename Word> bool meshBytesEqualWords(const u8* a, const u8* b, u32 bytes)
{
	while (bytes >= 16) {
		unsigned int difference = reinterpret_cast<const Word*>(a)->value ^ reinterpret_cast<const Word*>(b)->value;
		difference |= reinterpret_cast<const Word*>(a + 4)->value ^ reinterpret_cast<const Word*>(b + 4)->value;
		difference |= reinterpret_cast<const Word*>(a + 8)->value ^ reinterpret_cast<const Word*>(b + 8)->value;
		difference |= reinterpret_cast<const Word*>(a + 12)->value ^ reinterpret_cast<const Word*>(b + 12)->value;
		if (difference) return false;
		a += 16; b += 16; bytes -= 16;
	}
	while (bytes >= 4) {
		if (reinterpret_cast<const Word*>(a)->value != reinterpret_cast<const Word*>(b)->value) return false;
		a += 4; b += 4; bytes -= 4;
	}
	while (bytes--) if (*a++ != *b++) return false;
	return true;
}

bool meshBytesEqual(const void* left, const void* right, u32 bytes)
{
	const auto* a = static_cast<const u8*>(left);
	const auto* b = static_cast<const u8*>(right);
	if ((reinterpret_cast<uintptr_t>(a) | reinterpret_cast<uintptr_t>(b)) & 3)
		return meshBytesEqualWords<MeshUnalignedWord>(a, b, bytes);
	return meshBytesEqualWords<MeshAlignedWord>(a, b, bytes);
}

#include "PspGxMesh.inl"

bool bindSpecularLookup()
{
	f32 attenuation[6];
	memcpy(attenuation, sState.specularLight.a, sizeof(f32)*3);
	memcpy(attenuation+3, sState.specularLight.k, sizeof(f32)*3);
	SpecularLookup* lookup = nullptr;
	for (auto& candidate : sSpecularLookups)
		if (candidate.valid && !memcmp(candidate.attenuation, attenuation, sizeof(attenuation))) { lookup = &candidate; break; }
	if (!lookup) {
		for (auto& candidate : sSpecularLookups)
			if (!candidate.valid || candidate.gpuEpoch != sMeshCacheEpoch) { lookup = &candidate; break; }
		// Never overwrite a curve referenced by an outstanding GE draw.
		if (!lookup) return false;
		for (u32 x = 0; x < 256; ++x) {
			f32 dot = MAX(0.0f, (x+0.5f)/128.0f-1.0f);
			f32 numerator = attenuation[0]+attenuation[1]*dot+attenuation[2]*dot*dot;
			f32 denominator = attenuation[3]+attenuation[4]*dot+attenuation[5]*dot*dot;
			f32 value = dot > 0 && denominator > 1e-8f ? MAX(0.0f, MIN(1.0f, numerator/denominator)) : 0;
			u32 intensity = u32(value*255+0.5f);
			for (u32 y = 0; y < 8; ++y) lookup->pixels[texturePixelOffset(x,y,256,8)] = rgbaTo4444(intensity,intensity,intensity,255);
		}
		memcpy(lookup->attenuation, attenuation, sizeof(attenuation));
		lookup->valid = true;
		sceKernelDcacheWritebackRange(lookup->pixels, sizeof(lookup->pixels));
	}
	lookup->gpuEpoch = sMeshCacheEpoch;
	sBoundTexture = nullptr; // Static lookup buffers have their own GPU lifetime.
	sState.raster.knownValues &= ~2048U;
	sceGuTexMode(GU_PSM_4444, 0, 0, GU_TRUE);
	sceGuTexImage(0,256,8,256,lookup->pixels);
	sceGuTexFilter(GU_LINEAR,GU_LINEAR);
	sceGuTexWrap(GU_CLAMP,GU_CLAMP);
	sceGuTexScale(1,1); sceGuTexOffset(0,0);
	sState.textureEnabled = true;
	sState.texSource = GX_TG_NRM;
	sState.texType = GX_TG_MTX2X4;
	sState.texMatrix = GX_TEXMTX0;
	sState.materialTexCoord = 0;
	sState.normalTextureByPosition = true;
	for (u32 i = 0; i < 10; ++i) {
		const Mtx& normal = sState.normalMatrixValid[i] ? sState.normalMatrices[i] : sState.positionMatrices[i];
		Mtx& texture = sState.textureMatrices[i];
		memset(texture,0,sizeof(Mtx));
		// DGX's matrices are rigid/uniformly scaled. Remove scale before the
		// half-vector dot product so growth animation does not brighten shine.
		f32 length = sqrtf(normal[0][0]*normal[0][0]+normal[1][0]*normal[1][0]+normal[2][0]*normal[2][0]);
		f32 scale = length > 1e-8f ? 0.5f/length : 0;
		for (u32 column = 0; column < 3; ++column)
			for (u32 row = 0; row < 3; ++row) texture[0][column] += scale*sState.specularLight.ldir[row]*normal[row][column];
		texture[0][3] = texture[1][3] = 0.5f; texture[2][3] = 1;
	}
	return true;
}

} // namespace

namespace PikminPsp {
void setPresentationInterval(u32 refreshes) { sPresentationInterval = refreshes ? refreshes : 1; }

MeshValidationScope::MeshValidationScope() : previous(sMeshValidationScope), modelRevision(0) { sMeshValidationScope = this; }
MeshValidationScope::~MeshValidationScope() { sMeshValidationScope = previous; }

u64 nextMeshRevision()
{
	static u64 revision;
	return ++revision;
}

void bindMeshRevision(u64 revision)
{
	if (sMeshValidationScope) sMeshValidationScope->modelRevision = revision;
}

void drawMovieFrame(const u16* pixels, u32 width, u32 height, u32 stride)
{
	if (!sState.listOpen || !pixels) return;
	reserveDisplayListMemory(512);
	publishTransientVertices();
	sCachedDrawBatch = 0;
	setGuEnabled(GU_DEPTH_TEST, false); setGuDepthMask(GU_TRUE);
	setGuEnabled(GU_BLEND, false); setGuEnabled(GU_ALPHA_TEST, false); setGuEnabled(GU_CULL_FACE, false);
	setGuEnabled(GU_FOG, false); setGuEnabled(GU_LIGHTING, false);
	setGuPixelMask(0); sceGuScissor(0, 0, kScreenWidth, kScreenHeight);
	setGuEnabled(GU_TEXTURE_2D, true);
	setGuTextureMapping(GU_TEXTURE_COORDS, GU_POSITION);
	sState.raster.knownValues &= ~2048U;
	sceGuTexMode(GU_PSM_5650, 0, 0, GU_FALSE);
	sceGuTexImage(0, 512, 512, stride, pixels);
	setGuTextureFunction(GU_TFX_REPLACE, GU_TCC_RGB);
	sceGuTexFilter(GU_LINEAR, GU_LINEAR); sceGuTexWrap(GU_CLAMP, GU_CLAMP);
	sceGuTexScale(1.0f, 1.0f); sceGuTexOffset(0.0f, 0.0f); sceGuTexFlush();
	struct Vertex { u16 u, v; s16 x, y, z; };
	int left = (kScreenWidth - width) / 2, top = (kScreenHeight - height) / 2;
	for (u32 x = 0; x < width; x += 64) {
		u32 end = MIN(x + 64, width);
		Vertex* pair = (Vertex*)sceGuGetMemory(sizeof(Vertex) * 2);
		pair[0] = {u16(x), 0, s16(left + x), s16(top), 0};
		pair[1] = {u16(end), u16(height), s16(left + end), s16(top + height), 0};
		sceGuDrawArray(GU_SPRITES, GU_TEXTURE_16BIT | GU_VERTEX_16BIT | GU_TRANSFORM_2D, 2, nullptr, pair);
	}
}
}

extern "C" {

void GXBegin(GXPrimitive type, GXVtxFmt, u16 numVertices)
{
	sState.primitive = type;
	sState.expectedVertices = numVertices;
	sState.vertexCount = 0;
	sState.inPrimitive = true;
	sState.verticesPretransformed = false;
	// Keep the original vertices followed by the expanded triangle list.  A
	// four-vertex GX quad therefore needs room for 4 + 6 vertices, not 4 + 2.
	u32 allocationCount = type == GX_QUADS ? (u32)numVertices + ((u32)numVertices / 4) * 6 : numVertices;
	sState.vertices = static_cast<PspGxVertex*>(allocateTransientVertices(sizeof(PspGxVertex) * allocationCount));
	if (!sState.vertices) sState.inPrimitive = false;
}

void PspGXPosition3f32(f32 x, f32 y, f32 z)
{
	if (!sState.inPrimitive || sState.vertexCount >= sState.expectedVertices) return;
	PspGxVertex& vertex = sState.vertices[sState.vertexCount++];
	vertex.u = vertex.v = 0.0f;
	vertex.colour = sState.particleColourEnabled ? sState.particleColour : sState.currentColour;
	vertex.x = x;
	vertex.y = y;
	vertex.z = z;
}

void PspGXPosition2f32(f32 x, f32 y) { PspGXPosition3f32(x, y, 0.0f); }
void PspGXPosition2s16(s16 x, s16 y) { PspGXPosition3f32((f32)x, (f32)y, 0.0f); }
void PspGXPosition2u16(u16 x, u16 y) { PspGXPosition3f32((f32)x, (f32)y, 0.0f); }
void PspGXPosition3s16(s16 x, s16 y, s16 z) { PspGXPosition3f32((f32)x, (f32)y, (f32)z); }
void PspGXPosition3u16(u16 x, u16 y, u16 z) { PspGXPosition3f32((f32)x, (f32)y, (f32)z); }
void PspGXNormal3f32(f32 x, f32 y, f32 z)
{
	PspGxVertex* vertex = currentVertex();
	if (vertex) generateTexCoord(*vertex, x, y, z, GX_TG_NRM);
}

void PspGXColor1u32(u32 colour)
{
	PspGxVertex* vertex = currentVertex();
	// Most game callers pass a u32 view of an in-memory GXColor.  On the
	// little-endian PSP that value is already in the ABGR layout GU expects.
	if (vertex && !sState.particleColourEnabled) vertex->colour = colour;
}

void PspGXColor4u8(u8 r, u8 g, u8 b, u8 a)
{
	PspGxVertex* vertex = currentVertex();
	if (vertex && !sState.particleColourEnabled) vertex->colour = GU_RGBA(r, g, b, a);
}

void PspGXTexCoord2f32(f32 u, f32 v)
{
	PspGxVertex* vertex = currentVertex();
	if (vertex && sState.texSource != GX_TG_NRM) {
		vertex->u = u;
		vertex->v = v;
		if (!sState.verticesPretransformed && sState.texSource >= GX_TG_TEX0 && sState.texSource <= GX_TG_TEX7)
			generateTexCoord(*vertex,u,v,0,sState.texSource);
	}
}

void PspGXTexCoord2s8(s8 u, s8 v)
{
	f32 scale = 1.0f / (1U << sState.attributes[GX_VA_TEX0].fraction);
	PspGXTexCoord2f32((f32)u * scale, (f32)v * scale);
}
void PspGXTexCoord2u8(u8 u, u8 v)
{
	f32 scale = 1.0f / (1U << sState.attributes[GX_VA_TEX0].fraction);
	PspGXTexCoord2f32((f32)u * scale, (f32)v * scale);
}
void PspGXTexCoord2s16(s16 u, s16 v)
{
	f32 scale = 1.0f / (1U << sState.attributes[GX_VA_TEX0].fraction);
	PspGXTexCoord2f32((f32)u * scale, (f32)v * scale);
}
void PspGXTexCoord2u16(u16 u, u16 v)
{
	f32 scale = 1.0f / (1U << sState.attributes[GX_VA_TEX0].fraction);
	PspGXTexCoord2f32((f32)u * scale, (f32)v * scale);
}

// Indexed display-list streams are handled in the next renderer stage.  Keep
// these entry points explicit so accidental raw FIFO use is harmless for now.
void PspGXWriteU8(u8) { }
void PspGXWriteU16(u16) { }
void PspGXWriteS16(s16) { }
void PspGXWriteU32(u32 value) { PspGXColor1u32(value); }
void PspGXWriteF32(f32) { }

void PspGXEnd(void)
{
	if (!sState.inPrimitive) return;
	if (!paletteMaterial() && rampMaterial()) {
		for (u32 i = 0; i < sState.vertexCount; ++i) sState.vertices[i].colour = rampPrimaryColour(sState.vertices[i].colour);
	} else if (materialColourOverride()) {
		u32 colour = materialPrimaryColour();
		for (u32 i = 0; i < sState.vertexCount; ++i) sState.vertices[i].colour = colour;
	} else if (prepareMaterialTint()) {
		for (u32 i = 0; i < sState.vertexCount; ++i) sState.vertices[i].colour = materialTint(sState.vertices[i].colour);
	}
	if (!sState.verticesPretransformed) for (u32 i = 0; i < sState.vertexCount; ++i) {
		PspGxVertex& vertex = sState.vertices[i];
		generateTexCoord(vertex, vertex.x, vertex.y, vertex.z);
	}
	if (sState.verticesPretransformed) {
		loadGuIdentityMatrix();
	} else loadGuPositionMatrix(sState.currentPositionMatrix);
	if (sState.primitive == GX_QUADS) {
		u32 sourceCount = sState.vertexCount;
		PspGxVertex* source = sState.vertices;
		PspGxVertex* triangles = source + sourceCount;
		u32 triangleCount = 0;
		for (u32 i = 0; i + 3 < sourceCount; i += 4) {
			triangles[triangleCount++] = source[i + 0];
			triangles[triangleCount++] = source[i + 1];
			triangles[triangleCount++] = source[i + 2];
			triangles[triangleCount++] = source[i + 0];
			triangles[triangleCount++] = source[i + 2];
			triangles[triangleCount++] = source[i + 3];
		}
		submitVertices(triangles, triangleCount, GU_TRIANGLES);
	} else {
		submitVertices(sState.vertices, sState.vertexCount, guPrimitive(sState.primitive));
	}
	sState.inPrimitive = false;
	sState.verticesPretransformed = false;
}

GXFifoObj* GXInit(void*, u32)
{
	clearMeshCache();
	sTimings = {};
	snapshotPerformanceCounters();
	sTimings.start = sceKernelGetSystemTimeLow();
	memset(&sState, 0, sizeof(sState));
	sTevRampDirty = sTevLitDirty = true;
	sMeshTimingSequence = 0;
	sState.currentColour = 0xffffffff;
	sState.vertexMaterial = true;
	sState.ambientColour = 0x00ffffff;
	sState.specularMaterial = (GXColor){255,255,255,255};
	sBoundTexture = nullptr;
	sState.clearColour = 0xff000000;
	sState.clearDepth = 0;
	sceGuInit();
	sState.raster = {};
	sceDisplaySetMode(0, kScreenWidth, kScreenHeight);
	sceGuStart(GU_DIRECT, sGxDisplayList);
	sceGuDrawBuffer(GU_PSM_8888, (void*)0, kBufferWidth);
	sceGuDispBuffer(kScreenWidth, kScreenHeight, (void*)kFrameBytes, kBufferWidth);
	sceGuDepthBuffer((void*)(kFrameBytes * 3), kBufferWidth);
	sSpareFrameBuffer = (void*)(kFrameBytes * 2);
	guSwapBuffersCallback(swapTripleBuffers);
	guSwapBuffersBehaviour(PSP_DISPLAY_SETBUF_NEXTFRAME);
	sceGuOffset(2048 - kScreenWidth / 2, 2048 - kScreenHeight / 2);
	sceGuViewport(2048, 2048, kScreenWidth, kScreenHeight);
	sceGuDepthRange(65535, 0);
	sceGuScissor(0, 0, kScreenWidth, kScreenHeight);
	setGuEnabled(GU_SCISSOR_TEST, true);
	setGuEnabled(GU_CLIP_PLANES, true);
	sceGuShadeModel(GU_SMOOTH);
	sceGuTexLevelMode(GU_TEXTURE_AUTO, kTextureLevelBias);
	setGuFrontFace(GU_CW);
	setGuDepthMask(GU_FALSE); setGuDepthFunction(GU_GEQUAL);
	setGuEnabled(GU_DEPTH_TEST, false); setGuEnabled(GU_BLEND, false);
	setGuEnabled(GU_ALPHA_TEST, false); setGuEnabled(GU_FOG, false);
	setGuPixelMask(0);
	// Match the working OOT PSP renderer: sceGuDrawArray consumes GE matrix
	// state directly, so initialise it with sceGuSetMatrix rather than GUM's
	// deferred software stacks.
	ScePspFMatrix4 identity = identityMatrix();
	sceGuSetMatrix(GU_PROJECTION, &identity);
	sceGuSetMatrix(GU_VIEW, &identity);
	sceGuSetMatrix(GU_MODEL, &identity);
	sState.guPositionMatrixValid = false;
	finishGuList();
	sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);
	meshCacheGpuIdle();
	sceDisplayWaitVblankStart();
	sceGuDisplay(GU_TRUE);
	void* displayBuffer = reinterpret_cast<void*>((reinterpret_cast<uintptr_t>(sceGeEdramGetAddr()) | 0x40000000U) + kFrameBytes);
	sceDisplaySetFrameBuf(displayBuffer, kBufferWidth, GU_PSM_8888, PSP_DISPLAY_SETBUF_NEXTFRAME);
	sPresentationRetrace = sceDisplayGetVcount();
	sPresentationInterval = 1;
	sceGuStart(GU_DIRECT, sGxDisplayList);
	sState.guInitialised = true;
	sState.listOpen = true;
	sState.displayEnabled = true;
	for (u32 i = 0; i < ARRAY_SIZE(sState.positionMatrices); ++i) {
		memset(sState.positionMatrices[i], 0, sizeof(Mtx));
		sState.positionMatrices[i][0][0] = 1.0f;
		sState.positionMatrices[i][1][1] = 1.0f;
		sState.positionMatrices[i][2][2] = 1.0f;
	}
	return &sFifo;
}

void GXSetProjection(const Mtx44 matrix, GXProjectionType)
{
	// GX clips z to [-w,0] while the GE uses [-w,w]. Remapping doubles the
	// precision of the 16-bit depth buffer and restores far clipping.
	Mtx44 remapped;
	memcpy(remapped, matrix, sizeof(remapped));
	for (u32 column = 0; column < 4; ++column) remapped[2][column] = matrix[2][column] * 2 + matrix[3][column];
	ScePspFMatrix4 converted = projectionMatrix(remapped);
	sceGuSetMatrix(GU_PROJECTION, &converted);
	sState.transform3D = true;
	// Unit view-space planes for culling: left, right, bottom, top, eye.
	sState.viewPlanesValid = true;
	for (u32 i = 0; i < 5; ++i) {
		f32* plane = sState.viewPlanes[i];
		for (u32 column = 0; column < 4; ++column)
			plane[column] = matrix[3][column] + (i < 4 ? matrix[i / 2][column] * (i & 1 ? -1.0f : 1.0f) : 0.0f);
		f32 length = sqrtf(plane[0]*plane[0] + plane[1]*plane[1] + plane[2]*plane[2]);
		if (length < 1e-8f) { plane[0] = plane[1] = plane[2] = 0; plane[3] = 1; continue; } // Orthographic: w is constant.
		for (u32 column = 0; column < 4; ++column) plane[column] /= length;
	}
}

void GXLoadPosMtxImm(const Mtx matrix, u32 id)
{
	u32 index = MIN(id / 3, 9U);
	if (!meshBytesEqual(sState.positionMatrices[index], matrix, sizeof(Mtx))) {
		memcpy(sState.positionMatrices[index], matrix, sizeof(Mtx));
		if (sState.guPositionMatrix == index) sState.guPositionMatrixValid = false;
	}
	// Publish the selected matrix only when geometry consumes it. A rigid
	// mesh can select another slot and skinning uses identity plus GE bones.
}

void GXLoadNrmMtxImm(const Mtx matrix, u32 id) {
	u32 index = MIN(id/3, 9U); memcpy(sState.normalMatrices[index], matrix, sizeof(Mtx)); sState.normalMatrixValid[index] = true;
}
void GXLoadTexMtxImm(const Mtx matrix, u32 id, GXTexMtxType type) {
	if (id >= GX_TEXMTX0 && id < GX_IDENTITY) {
	Mtx& out = sState.textureMatrices[(id - GX_TEXMTX0) / 3];
	memcpy(out, matrix, type == GX_MTX2x4 ? sizeof(f32)*8 : sizeof(Mtx));
	if (type == GX_MTX2x4) { out[2][0] = out[2][1] = out[2][2] = 0; out[2][3] = 1; }
	}
}
void GXSetCurrentMtx(u32 id)
{
	sState.currentPositionMatrix = MIN(id / 3, 9U);
}

void GXSetViewport(f32 left, f32 top, f32 width, f32 height, f32, f32)
{
	int screenWidth = (int)(width * 480.0f / 640.0f);
	int screenHeight = (int)(height * 272.0f / 480.0f);
	int centerX = (int)(left * 480.0f / 640.0f) + screenWidth / 2;
	int centerY = (int)(top * 272.0f / 480.0f) + screenHeight / 2;
	sceGuViewport(2048 + centerX - 240, 2048 + centerY - 136, screenWidth, screenHeight);
}

void GXSetScissor(u32 left, u32 top, u32 width, u32 height)
{
	int x0 = (int)(left * 480 / 640);
	int y0 = (int)(top * 272 / 480);
	int x1 = (int)((left + width) * 480 / 640);
	int y1 = (int)((top + height) * 272 / 480);
	sceGuScissor(x0, y0, x1, y1);
}

void GXSetCullMode(GXCullMode mode)
{
	if (mode == GX_CULL_NONE) {
		setGuEnabled(GU_CULL_FACE, false);
	} else {
		setGuEnabled(GU_CULL_FACE, true);
		setGuFrontFace(mode == GX_CULL_FRONT ? GU_CCW : GU_CW);
	}
}

void GXSetZMode(GXBool compareEnable, GXCompare function, GXBool updateEnable)
{
	if (compareEnable) setGuEnabled(GU_DEPTH_TEST, true); else setGuEnabled(GU_DEPTH_TEST, false);
	setGuDepthFunction(guDepthCompare(function));
	setGuDepthMask(updateEnable ? GU_FALSE : GU_TRUE);
}

void GXSetBlendMode(GXBlendMode mode, GXBlendFactor source, GXBlendFactor destination, GXLogicOp)
{
	if (mode == GX_BM_NONE) {
		setGuEnabled(GU_BLEND, false);
		return;
	}
	setGuEnabled(GU_BLEND, true);
	u32 sourceFix = source == GX_BL_ONE ? 0xffffffff : 0;
	u32 destinationFix = destination == GX_BL_ONE ? 0xffffffff : 0;
	setGuBlend(mode == GX_BM_SUBTRACT ? GU_REVERSE_SUBTRACT : GU_ADD, guBlendFactor(source), guBlendFactor(destination), sourceFix,
	               destinationFix);
}

// The GU has a fixed rasterized line width.  Wider GX lines will be expanded
// to camera-facing quads once the indexed-geometry path is enabled.
void GXSetLineWidth(u8, GXTexOffset) { }
void GXSetPointSize(u8, GXTexOffset) { }
void GXSetNumTexGens(u8 count) { sState.textureEnabled = count != 0 && !sState.textureLoadFailed; }
void GXClearVtxDesc(void)
{
	for (u32 i = 0; i < GX_VA_MAX_ATTR; ++i) sState.attributes[i].source = GX_NONE;
	memset(sState.attributeSources, GX_NONE, sizeof(sState.attributeSources));
}
void GXSetVtxDesc(GXAttr attribute, GXAttrType source)
{
	if ((u32)attribute < GX_VA_MAX_ATTR) {
		sState.attributes[attribute].source = source;
		sState.attributeSources[attribute] = source;
	}
}
void GXSetVtxDescv(GXVtxDescList* list)
{
	if (!list) return;
	for (; list->attr != GX_VA_NULL; ++list) GXSetVtxDesc(list->attr, list->type);
}
void GXSetVtxAttrFmt(GXVtxFmt, GXAttr attribute, GXCompCnt count, GXCompType type, u8 fraction)
{
	if ((u32)attribute >= GX_VA_MAX_ATTR) return;
	sState.attributes[attribute].count = count;
	sState.attributes[attribute].componentType = type;
	sState.attributes[attribute].fraction = fraction;
}
void GXSetVtxAttrFmtv(GXVtxFmt format, GXVtxAttrFmtList* list)
{
	if (!list) return;
	for (; list->attr != GX_VA_NULL; ++list) GXSetVtxAttrFmt(format, list->attr, list->count, list->type, list->frac);
}
void GXSetArray(GXAttr attribute, void* array, u8 stride)
{
	if ((u32)attribute >= GX_VA_MAX_ATTR) return;
	sState.attributes[attribute].array = static_cast<u8*>(array);
	sState.attributes[attribute].stride = stride;
}
void GXInvalidateVtxCache(void) { }

void GXFlush(void) { }
void GXDrawDone(void) { }
void GXPixModeSync(void) { }
OSThread* GXSetCurrentGXThread(void) { return OSGetCurrentThread(); }

void GXSetDispCopySrc(u16, u16, u16, u16) { }
void GXSetDispCopyDst(u16, u16) { }
u32 GXSetDispCopyYScale(f32) { return kScreenHeight; }
void GXSetTexCopySrc(u16 left, u16 top, u16 width, u16 height) {
	sState.copyLeft = left; sState.copyTop = top; sState.copyWidth = width; sState.copyHeight = height;
}
void GXSetTexCopyDst(u16 width, u16 height, GXTexFmt format, GXBool) {
	sState.copyDestWidth = width; sState.copyDestHeight = height; sState.copyFormat = format;
}
void GXSetCopyFilter(GXBool, const u8[12][2], GXBool, const u8[7]) { }
void GXSetCopyClear(GXColor colour, u32 depth)
{
	sState.clearColour = GU_RGBA(colour.r, colour.g, colour.b, colour.a);
	u32 gxDepth = depth > 0xffff ? depth >> 8 : depth;
	if (gxDepth > 0xffff) gxDepth = 0xffff;
	// GX clears to its far value (normally 0xffff/0xffffff).  Convert that
	// value to the reversed PSP depth range used above.
	sState.clearDepth = 0xffff - gxDepth;
}
void GXCopyDisp(void*, GXBool clear)
{
	if (!sState.guInitialised || !sState.listOpen) return;
	if (sDebugFrameCount < 12 || sDebugFrameCount == 120 || sDebugFrameCount == 300 || sDebugFrameCount == 600) {
		OSReport("Pikmin PSP GX frame %u: draws=%u vertices=%u textured=%u textures=%u failed=%u batched=%u\n", sDebugFrameCount,
		         sDebugDrawCalls, sDebugVertexCount, sDebugTexturedDrawCalls, sDebugTextureLoads, sDebugTextureFailures,
		         sDebugBatchedPrimitives);
	}
	++sDebugFrameCount;
	// Rotate the phase so a stable draw order samples all material positions.
	sMeshTimingSequence = sDebugFrameCount;
	u32 waitStart = sceKernelGetSystemTimeLow();
	finishGuList();
	sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);
	meshCacheGpuIdle();
	sTimings.presentWait += (u32)(sceKernelGetSystemTimeLow() - waitStart);
	if (!PikminPsp::waitForFrameRetrace(sPresentationRetrace, sPresentationInterval)) ++sTimings.pacingBypasses;
	sState.drawBufferOffset = reinterpret_cast<uintptr_t>(sceGuSwapBuffers());
	sPresentationRetrace = sceDisplayGetVcount();
	if (!sState.displayEnabled) {
		sceGuDisplay(GU_TRUE);
		sState.displayEnabled = true;
	}
	sceGuStart(GU_DIRECT, sGxDisplayList);
	sState.listOpen = true;
	if (clear) {
		sceGuClearColor(sState.clearColour);
		sceGuClearDepth((u16)sState.clearDepth);
		sceGuClear(GU_COLOR_BUFFER_BIT | GU_DEPTH_BUFFER_BIT);
		sState.raster = {};
	}
	recordFrameTimings();
	sDebugDrawCalls = 0;
	sDebugVertexCount = 0;
	sDebugTexturedDrawCalls = 0;
	sDebugTextureLoads = 0;
	sDebugTextureFailures = 0;
	sDebugBatchedPrimitives = 0;
}
// Shadow maps are GX tiled I8 buffers. Keep the CPU copy in that format so
// eviction and re-upload use the same endian-safe decoder as ordinary assets.
void copyFramebuffer(u8* output, const u32* framebuffer)
{
	const u32 width = sState.copyDestWidth, height = sState.copyDestHeight;
	for (u32 y = 0; y < height; ++y) for (u32 x = 0; x < width; ++x) {
		u32 sx = MIN((sState.copyLeft + (2*x+1)*sState.copyWidth/(2*width))*kScreenWidth/640, kScreenWidth-1U);
		u32 sy = MIN((sState.copyTop + (2*y+1)*sState.copyHeight/(2*height))*kScreenHeight/480, kScreenHeight-1U);
		u32 colour = framebuffer[sy*kBufferWidth + sx];
		u32 r = colour & 255, g = (colour >> 8) & 255, b = (colour >> 16) & 255;
		if (sState.copyFormat == GX_TF_I8) {
			u32 offset = ((y/4)*((width+7)/8)+x/8)*32 + (y%4)*8 + x%8;
			output[offset] = (77*r + 150*g + 29*b) >> 8;
		} else if (sState.copyFormat == GX_TF_RGB565) {
			u32 offset = ((y/4)*((width+3)/4)+x/4)*32 + ((y%4)*4+x%4)*2;
			u16 packed = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3);
			output[offset] = packed >> 8; output[offset+1] = packed;
		}
	}
}
void GXCopyTex(void* destination, GXBool clear) {
	if (!destination || !sState.listOpen || !sState.copyDestWidth || !sState.copyDestHeight) return;
	if (sState.copyFormat != GX_TF_I8 && sState.copyFormat != GX_TF_RGB565) return;
	u32 copyStart = sceKernelGetSystemTimeLow();
	finishGuList(); sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);
	meshCacheGpuIdle();
	const u32* framebuffer = reinterpret_cast<const u32*>((reinterpret_cast<uintptr_t>(sceGeEdramGetAddr()) | 0x40000000U) + sState.drawBufferOffset);
	copyFramebuffer(static_cast<u8*>(destination), framebuffer);
	// Refresh in place: DGX caches the active Texture pointer and may omit
	// GXLoadTexObj when this same render target is sampled again.
	refreshCopiedTexture(destination, sState.copyFormat);
	sceGuStart(GU_DIRECT, sGxDisplayList);
	sceGuTexFlush();
	if (clear) {
		sceGuClearColor(sState.clearColour); sceGuClearDepth(sState.clearDepth);
		sceGuClear(GU_COLOR_BUFFER_BIT | GU_DEPTH_BUFFER_BIT);
		sState.raster = {};
	}
	sTimings.copyTime += (u32)(sceKernelGetSystemTimeLow() - copyStart);
	++sTimings.copies;
}

void GXSetColorUpdate(GXBool enabled) { setGuPixelMask(enabled ? 0 : 0xffffffff); }
void GXSetAlphaUpdate(GXBool) { }
void GXSetZCompLoc(GXBool) { }
void GXSetPixelFmt(GXPixelFmt, GXZFmt16) { }
void GXSetDither(GXBool enabled) { if (enabled) setGuEnabled(GU_DITHER, true); else setGuEnabled(GU_DITHER, false); }
void GXSetCoPlanar(GXBool) { }
void GXSetScissorBoxOffset(s32, s32) { }
void GXSetAlphaCompare(GXCompare compare0, u8 reference0, GXAlphaOp, GXCompare, u8)
{
	if (compare0 == GX_ALWAYS) {
		setGuEnabled(GU_ALPHA_TEST, false);
	} else {
		setGuEnabled(GU_ALPHA_TEST, true);
		setGuAlpha(guCompare(compare0), reference0, 0xff);
	}
}
void GXSetFog(GXFogType type, f32 start, f32 end, f32, f32, GXColor colour)
{
	if (type == GX_FOG_NONE) {
		setGuEnabled(GU_FOG, false);
	} else {
		setGuEnabled(GU_FOG, true);
		sceGuFog(start, end, GU_RGBA(colour.r, colour.g, colour.b, colour.a));
	}
}
void GXSetFogRangeAdj(GXBool, u16, GXFogAdjTable*) { }

void GXSetTexCoordGen2(GXTexCoordID id, GXTexGenType type, GXTexGenSrc source, u32 matrix, GXBool, u32) {
	if ((u32)id < 8) sState.texGens[id] = {type, source, matrix};
	if (id == GX_TEXCOORD0) { sState.texSource = source; sState.texType = type; sState.texMatrix = matrix; }
}
void GXSetNumTevStages(u8 count) { sState.tevStageCount = count; sTevRampDirty = sTevLitDirty = true; }
void GXSetTevOp(GXTevStageID stage, GXTevMode mode)
{
	// The convenience API must replace stale combiner recipes as well.
	GXTevColorArg colour = stage == GX_TEVSTAGE0 ? GX_CC_RASC : GX_CC_CPREV;
	GXTevAlphaArg alpha = stage == GX_TEVSTAGE0 ? GX_CA_RASA : GX_CA_APREV;
	switch (mode) {
	case GX_DECAL:
		GXSetTevColorIn(stage, colour, GX_CC_TEXC, GX_CC_TEXA, GX_CC_ZERO);
		GXSetTevAlphaIn(stage, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, alpha); break;
	case GX_BLEND:
		GXSetTevColorIn(stage, colour, GX_CC_ONE, GX_CC_TEXC, GX_CC_ZERO);
		GXSetTevAlphaIn(stage, GX_CA_ZERO, GX_CA_TEXA, alpha, GX_CA_ZERO); break;
	case GX_REPLACE:
		GXSetTevColorIn(stage, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_TEXC);
		GXSetTevAlphaIn(stage, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_TEXA); break;
	case GX_PASSCLR:
		GXSetTevColorIn(stage, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, colour);
		GXSetTevAlphaIn(stage, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, alpha); break;
	default:
		GXSetTevColorIn(stage, GX_CC_ZERO, GX_CC_TEXC, colour, GX_CC_ZERO);
		GXSetTevAlphaIn(stage, GX_CA_ZERO, GX_CA_TEXA, alpha, GX_CA_ZERO); break;
	}
	GXSetTevColorOp(stage, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GXSetTevAlphaOp(stage, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	if (stage == GX_TEVSTAGE0) {
		sState.particleColourEnabled = false;
		sState.multiplyTevColour0 = false;
		sState.paletteColourBlend = false;
	}
}
void GXSetTevColorIn(GXTevStageID stage, GXTevColorArg a, GXTevColorArg b, GXTevColorArg c, GXTevColorArg d)
{
	sTevRampDirty = sTevLitDirty = true;
	if ((u32)stage < 16) { auto& info = sState.stages[stage]; info.colour[0]=a; info.colour[1]=b; info.colour[2]=c; info.colour[3]=d; }
	if (stage == GX_TEVSTAGE0) {
		sState.multiplyTevColour0 = a == GX_CC_ZERO && d == GX_CC_ZERO
		    && ((b == GX_CC_C0 && c == GX_CC_RASC) || (b == GX_CC_RASC && c == GX_CC_C0));
		sState.paletteColourBlend = a == GX_CC_C0 && b == GX_CC_ZERO && c == GX_CC_TEXC && d == GX_CC_TEXC;
	}
	if (stage == GX_TEVSTAGE3) sState.paletteFinalColour = a == GX_CC_ZERO && b == GX_CC_RASC && c == GX_CC_CPREV && d == GX_CC_ZERO;
}
void GXSetTevAlphaIn(GXTevStageID stage, GXTevAlphaArg a, GXTevAlphaArg b, GXTevAlphaArg c, GXTevAlphaArg d)
{
	// Particle presets source opacity from REG0, not the raster colour or
	// the environment register written by setPrimEnv immediately afterwards.
	// GU modulates the texture with this primary colour (an approximation of
	// the RGB TEV presets), preserving the particle's animated alpha.
	if (stage == GX_TEVSTAGE0)
		sState.particleColourEnabled = a == GX_CA_ZERO && b == GX_CA_TEXA && c == GX_CA_A0 && d == GX_CA_ZERO;
	sTevRampDirty = sTevLitDirty = true;
	if ((u32)stage < 16) {
		auto& info = sState.stages[stage]; info.alpha[0]=a; info.alpha[1]=b; info.alpha[2]=c; info.alpha[3]=d;
		u16 mask = 1U << stage;
		if (a == GX_CA_ZERO && b == GX_CA_A0 && c == GX_CA_KONST && d == GX_CA_ZERO) sState.registerAlphaStages |= mask;
		else sState.registerAlphaStages &= ~mask;
	}
}
void GXSetTevColorOp(GXTevStageID stage, GXTevOp op, GXTevBias bias, GXTevScale scale, GXBool, GXTevRegID output)
{
	sTevRampDirty = sTevLitDirty = true;
	if ((u32)stage < 16) { auto& info = sState.stages[stage]; info.op=op; info.bias=bias; info.scale=scale; info.output=output; }
	if (stage == GX_TEVSTAGE0) { sState.tevColourOp = op; sState.tevColourBias = bias; sState.tevColourScale = scale; }
}
void GXSetTevAlphaOp(GXTevStageID stage, GXTevOp op, GXTevBias bias, GXTevScale scale, GXBool, GXTevRegID out)
{
	sTevRampDirty = sTevLitDirty = true;
	if ((u32)stage < 16) { auto& info = sState.stages[stage]; info.alphaOp=op; info.alphaBias=bias; info.alphaScale=scale; info.alphaOutput=out; }
	if (stage == GX_TEVSTAGE3) sState.paletteFinalAlphaOp = op == GX_TEV_ADD && bias == GX_TB_ZERO
	    && scale == GX_CS_SCALE_1 && out == GX_TEVPREV;
}
void setTevRegister(GXTevRegID reg, s16 r, s16 g, s16 b, s16 a)
{
	if ((u32)reg >= 4) return;
	const TevRegister value = {{r, g, b, a}};
	if (!memcmp(&sState.tevRegisters[reg], &value, sizeof(value))) return;
	sState.tevRegisters[reg] = value;
	sTevRampDirty = sTevLitDirty = true;
}
void GXSetTevColor(GXTevRegID reg, GXColor colour)
{
	setTevRegister(reg, colour.r, colour.g, colour.b, colour.a);
	// TEV registers and raster material color are independent GX state.
	// Writing a black environment/konst color must not blacken later draws.
	if (reg == GX_TEVREG0) {
		sState.particleColour = GU_RGBA(colour.r, colour.g, colour.b, colour.a);
		sState.tevColour0 = (GXColorS10){colour.r, colour.g, colour.b, colour.a};
	}
}
void GXSetTevColorS10(GXTevRegID reg, GXColorS10 colour)
{
	setTevRegister(reg, colour.r, colour.g, colour.b, colour.a);
	if (reg == GX_TEVREG0) sState.tevColour0 = colour;
}
void GXSetTevKColor(GXTevKColorID id, GXColor colour) { if ((u32)id < 4) sState.konstColours[id] = colour; sTevRampDirty = sTevLitDirty = true; }
void GXSetTevKColorSel(GXTevStageID stage, GXTevKColorSel selector) { if ((u32)stage < 16) sState.konstColourSelectors[stage] = selector; sTevRampDirty = sTevLitDirty = true; }
void GXSetTevKAlphaSel(GXTevStageID stage, GXTevKAlphaSel selector) { if ((u32)stage < 16) sState.konstAlphaSelectors[stage] = selector; sTevRampDirty = sTevLitDirty = true; }
void GXSetTevSwapMode(GXTevStageID, GXTevSwapSel, GXTevSwapSel) { }
void GXSetTevSwapModeTable(GXTevSwapSel, GXTevColorChan, GXTevColorChan, GXTevColorChan, GXTevColorChan) { }
void GXSetTevOrder(GXTevStageID stage, GXTexCoordID coord, GXTexMapID map, GXChannelID channel) {
	sTevRampDirty = sTevLitDirty = true;
	if ((u32)stage < 16) { auto& info=sState.stages[stage]; info.texCoord=coord; info.texMap=map; info.channel=channel; info.ordered=true; }
}

void GXInitTexObj(GXTexObj* object, void* image, u16 width, u16 height, GXTexFmt format, GXTexWrapMode sWrap,
	              GXTexWrapMode tWrap, GXBool mipmap)
{
	if (!object) return;
	memset(object, 0, sizeof(*object));
	GXTexObjPriv* texture = reinterpret_cast<GXTexObjPriv*>(object);
	texture->mode0 = ((u32)sWrap << 16) | (u32)tWrap;
	texture->image0 = ((u32)width << 16) | height;
	texture->image3 = reinterpret_cast<u32>(image);
	texture->format = format;
	texture->flags = mipmap ? 1 : 0;
	texture->mode1 = 1; // GX defaults to linear filtering.
	verifyTextureSource(image);
}
void GXInitTexObjLOD(GXTexObj* object, GXTexFilter minFilter, GXTexFilter magFilter, f32, f32, f32, GXBool, GXBool,
	                 GXAnisotropy)
{
	if (!object) return;
	GXTexObjPriv* texture = reinterpret_cast<GXTexObjPriv*>(object);
	texture->mode1 = (minFilter != GX_NEAR || magFilter != GX_NEAR) ? 1 : 0;
}
void GXLoadTexObj(GXTexObj* object, GXTexMapID id)
{
	if (!object || (u32)id >= 8) return;
	sState.textures[id] = {*reinterpret_cast<GXTexObjPriv*>(object), true};
	// Convert additional samplers only when a supported material pass uses them.
	if (id != GX_TEXMAP0) return;
	PikminPsp::PerformanceScope timing(PikminPsp::PerformanceTexture);
	GXTexObjPriv* source = reinterpret_cast<GXTexObjPriv*>(object);
	u16 width = source->image0 >> 16;
	u16 height = source->image0 & 0xffff;
	const u32 sWrap = (source->mode0 >> 16) & 0xffff, tWrap = source->mode0 & 0xffff;
	PspGxTexture* texture = convertTexture(reinterpret_cast<void*>(source->image3), width, height, source->format,
	                                       sWrap == GX_MIRROR, tWrap == GX_MIRROR);
	if (!texture) {
		++sDebugTextureFailures;
		++sTimings.textureFailures;
		sState.textureLoadFailed = true;
		sBoundTexture = nullptr;
		sState.textureEnabled = false;
		return;
	}
	++sDebugTextureLoads;
	sBoundTexture = texture;
	texture->gpuEpoch = sMeshCacheEpoch;
	sState.textureLoadFailed = false;
	bindTexture(*texture, source->mode1, sWrap, tWrap);
	sState.textureEnabled = true;
}
void GXInvalidateTexAll(void) { }

void GXInitLightAttn(GXLightObj* object, f32 a0, f32 a1, f32 a2, f32 k0, f32 k1, f32 k2)
{
	if (!object) return;
	GXLightObjPriv* light = reinterpret_cast<GXLightObjPriv*>(object);
	light->a[0] = a0; light->a[1] = a1; light->a[2] = a2;
	light->k[0] = k0; light->k[1] = k1; light->k[2] = k2;
}
void GXInitLightPos(GXLightObj* object, f32 x, f32 y, f32 z)
{
	if (!object) return;
	GXLightObjPriv* light = reinterpret_cast<GXLightObjPriv*>(object);
	light->lpos[0] = x; light->lpos[1] = y; light->lpos[2] = z;
}
void GXInitLightDir(GXLightObj* object, f32 x, f32 y, f32 z)
{
	if (!object) return;
	GXLightObjPriv* light = reinterpret_cast<GXLightObjPriv*>(object);
	light->ldir[0] = x; light->ldir[1] = y; light->ldir[2] = z;
}
void GXInitSpecularDir(GXLightObj* object, f32 x, f32 y, f32 z) {
	if (!object) return;
	auto* light=reinterpret_cast<GXLightObjPriv*>(object);
	f32 hx=-x, hy=-y, hz=1-z, length=sqrtf(hx*hx+hy*hy+hz*hz);
	light->ldir[0]=length>1e-8f?hx/length:0; light->ldir[1]=length>1e-8f?hy/length:0; light->ldir[2]=length>1e-8f?hz/length:1;
	light->lpos[0]=-x*1048576.0f; light->lpos[1]=-y*1048576.0f; light->lpos[2]=-z*1048576.0f;
}
void GXInitLightColor(GXLightObj* object, GXColor colour)
{
	if (object) reinterpret_cast<GXLightObjPriv*>(object)->color = colour;
}
void GXLoadLightObjImm(GXLightObj* object, GXLightID id) {
	if (!object) return;
	const GXLightObjPriv& light = *reinterpret_cast<GXLightObjPriv*>(object);
	if (u32(id)&GX_LIGHT7) sState.specularLightLoaded = true;
	for (u32 i = 0; i < 8; ++i) if (u32(id) & (1U << i)) {
		GXLightObjPriv& slot = i == 7 ? sState.specularLight : sState.lights[i];
		if (!memcmp(&slot, &light, sizeof(slot))) continue;
		slot = light;
		++sState.lightRevision;
	}
}
void GXSetChanAmbColor(GXChannelID channel, GXColor colour) {
	if (channel==GX_COLOR0 || channel==GX_COLOR0A0) sState.ambientColour=GU_RGBA(colour.r, colour.g, colour.b, 0);
}
void GXSetChanMatColor(GXChannelID channel, GXColor colour) {
	if (channel==GX_COLOR1 || channel==GX_COLOR1A1) sState.specularMaterial=colour;
	else if (channel==GX_ALPHA1) sState.specularMaterial.a=colour.a;
	else sState.currentColour=GU_RGBA(colour.r,colour.g,colour.b,colour.a);
}
void GXSetNumChans(u8) { }
void GXSetChanCtrl(GXChannelID channel, GXBool enabled, GXColorSrc, GXColorSrc material, u32 lights, GXDiffuseFn diffuse, GXAttnFn attenuation) {
	if (channel==GX_COLOR0 || channel==GX_COLOR0A0) {
		sState.diffuseEnabled=enabled; sState.diffuseLights=lights&127; sState.diffuseFunction=diffuse; sState.vertexMaterial=material==GX_SRC_VTX;
	} else if (channel==GX_ALPHA0 && material==GX_SRC_VTX) sState.vertexMaterial=true; // Colours carry the alpha.
	if (channel==GX_COLOR1 || channel==GX_COLOR1A1) sState.specularEnabled=enabled && (lights&GX_LIGHT7) && attenuation==GX_AF_SPEC;
}

void GXBeginDisplayList(void*, u32) { }
u32 GXEndDisplayList(void) { return 0; }
static void drawMaterialList(void* displayList, u32 byteCount)
{
	if (!displayList || byteCount == 0) return;
	const u32 timingWeight = (sMeshTimingSequence++ % kMeshTimingInterval) == 0 ? kMeshTimingInterval : 0;
	if (timingWeight) ++sTimings.meshTimingSamples;
	PikminPsp::PerformanceScope timing(PikminPsp::PerformanceMesh, timingWeight);
	const u8* input = static_cast<const u8*>(displayList);
	const u8* end = input + byteCount;
	if (drawMeshList(input, end, timingWeight)) return;
	++sTimings.fallbackLists;
	while (input < end) {
		u8 command = *input++;
		if (command == GX_CMD_NOP) continue;
		u8 opcode = command & GX_OPCODE_MASK;
		if (opcode >= GX_CMD_DRAW_QUADS && opcode <= GX_CMD_DRAW_POINTS) {
			if (end - input < 2) break;
			u16 vertexCount = readBig16(input);
			sTimings.decodedVertices += vertexCount;
			GXBegin((GXPrimitive)opcode, (GXVtxFmt)(command & GX_VAT_MASK), vertexCount);
			sState.verticesPretransformed = true;
			for (u32 vertex = 0; vertex < vertexCount && input < end; ++vertex) decodeMeshVertex(input);
			PspGXEnd();
			continue;
		}
		switch (opcode) {
		case GX_CMD_LOAD_INDX_A:
		case GX_CMD_LOAD_INDX_B:
		case GX_CMD_LOAD_INDX_C:
		case GX_CMD_LOAD_INDX_D:
			input += MIN((u32)(end - input), 4U);
			break;
		case GX_CMD_LOAD_BP_REG:
			input += MIN((u32)(end - input), 4U);
			break;
		case GX_CMD_LOAD_CP_REG:
			input += MIN((u32)(end - input), 5U);
			break;
		case GX_CMD_LOAD_XF_REG:
			if (end - input >= 4) {
				u32 header = readBig32(input);
				u32 words = ((header >> 16) & 0xffff) + 1;
				input += MIN((u32)(end - input), words * 4);
			}
			break;
		case GX_CMD_CALL_DL:
			input += MIN((u32)(end - input), 8U);
			break;
		default:
			return;
		}
	}
}

void GXCallDisplayList(void* displayList, u32 byteCount)
{
	if (!displayList || !byteCount) return;
	bool extraPass = false;
	for (u32 i = 1; i < MIN(sState.tevStageCount, 16); ++i)
		if (secondaryTexturePass(sState.stages[i]) || specularStage(sState.stages[i])) extraPass = true;
	if (extraPass && litMaterial()) {
		// The program already covers specular light and the first sampler.
		extraPass = false;
		for (u32 i = 1; i < MIN(sState.tevStageCount, 16); ++i) extraPass = extraPass || litOverlay(sState.stages[i]);
	}
	if (!extraPass || rampMaterial()) { drawMaterialList(displayList, byteCount); return; }

	// Like the OOT PSP two-texture path, each pass has its own UV/color
	// stream. Persistent geometry remains immutable while the GE consumes it.
	const bool lit = litMaterial();
	const PspGxState saved = sState;
	drawMaterialList(displayList, byteCount);
	const GuRasterState baseRaster = sState.raster;
	const bool baseOrdered = meshOrdered();
	const u32 opacity = paletteMaterial() ? palettePrimaryColour() >> 24 : sState.currentColour >> 24;
	for (u32 i = 1; i < MIN(saved.tevStageCount, 16); ++i) {
		const auto& stage = saved.stages[i];
		u8 pass = secondaryTexturePass(stage);
		bool specular = !lit && specularStage(stage);
		if (lit ? !litOverlay(stage) : !pass && !specular) continue;
		if (pass == MaterialMultiply && opacity != 255) continue;
		if (specular) {
			const auto& normal = sState.attributes[GX_VA_NRM];
			const auto& nbt = sState.attributes[GX_VA_NBT];
			if ((normal.source == GX_NONE || !normal.array || normal.componentType != GX_F32)
			    && (nbt.source == GX_NONE || !nbt.array || nbt.componentType != GX_F32)) continue;
			if (!bindSpecularLookup()) continue;
			pass = MaterialAdd;
			const GXColor& light = saved.specularLight.color;
			const GXColor& material = saved.specularMaterial;
			sState.materialPassColour = GU_RGBA(light.r*material.r/255, light.g*material.g/255, light.b*material.b/255, opacity);
		} else {
			memcpy(sState.textureMatrices, saved.textureMatrices, sizeof(saved.textureMatrices));
			bindMaterialTexture(saved.textures[stage.texMap]);
			if (sState.textureLoadFailed) continue;
			const auto& gen = saved.texGens[stage.texCoord];
			sState.texSource = gen.source; sState.texType = gen.type; sState.texMatrix = gen.matrix;
			sState.materialTexCoord = stage.texCoord;
			sState.normalTextureByPosition = gen.source == GX_TG_NRM && gen.matrix >= GX_TEXMTX0 && gen.matrix < GX_IDENTITY
			    && sState.attributes[meshUvMatrixAttribute()].source == GX_NONE;
			sState.materialPassColour = GU_RGBA(255,255,255,pass == MaterialMultiply ? 255 : opacity);
		}
		sState.overlayOrdered = baseOrdered;
		prepareMaterialOverlay(baseRaster, pass);
		u32 draws = sDebugDrawCalls;
		drawMaterialList(displayList, byteCount);
		if (specular) sTimings.specularDraws += sDebugDrawCalls-draws;
		else sTimings.secondaryTextureDraws += sDebugDrawCalls-draws;
	}
	// DGX can omit rebinding unchanged textures/materials on its next draw.
	// Restore actual GE state as well as the GX shadow, including failed binds.
	if (saved.textures[0].valid) bindMaterialTexture(saved.textures[0]);
	else sBoundTexture = nullptr;
	bool restoreFailed = saved.textureEnabled && saved.textures[0].valid && sState.textureLoadFailed;
	restoreMaterialRaster(baseRaster);
	GuRasterState actualRaster = sState.raster;
	sState = saved;
	sState.raster = actualRaster;
	sTevRampDirty = sTevLitDirty = true;
	sState.guPositionMatrixValid = false;
	if (restoreFailed) { sState.textureLoadFailed = true; sState.textureEnabled = false; }
}

} // extern "C"
