// Native GU command recorder: verify the backend against the old per-vertex
// transform, including the retail title lists when extracted data is present.
#include <malloc.h>
static unsigned int allocationFailures;
static size_t textureAllocationBudget;
static size_t (*textureResidentBytes)();
static void* testMemalign(size_t alignment, size_t bytes) {
	if (allocationFailures) { --allocationFailures; return nullptr; }
	if (textureAllocationBudget && alignment == 16 && textureResidentBytes() + bytes > textureAllocationBudget) return nullptr;
	return memalign(alignment, bytes);
}
#define memalign testMemalign
#include "../src/port/psp/PspGxBackend.cpp"
#undef memalign
#include "../src/port/psp/PspDolphinCompat.cpp"
namespace std { using ::sqrtf; }
#include "../src/plugPikiYamashita/P2DPicture.cpp"

#include <array>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <vector>
#include <chrono>

namespace PikminPsp {
void performanceAdd(PerformanceMetric, u32) {}
u32 performanceCounter(PerformanceMetric) { return 0; }
u32 performanceThreadMicroseconds(bool) { return 0; }
bool resolvePath(char*, u32, const char*) { return false; }
}

namespace {
alignas(16) u8 memory[8 * 1024 * 1024];
u32 used;
u32 drawCalls;
u32 modelMatrixUploads;
u32 deferredDrawCalls;
u32 rasterCalls;
bool guEnabled[32];
int guDepthMask, guDepthFunction, guFrontFace;
u32 guBlend[5], guAlpha[3], guPixelMask;
bool recordGeometry = true;
ScePspFMatrix4 modelMatrix;
ScePspFMatrix4 textureGenerationMatrix;
int textureMappingMode, textureProjectionSource;
ScePspFMatrix4 bones[8];
std::vector<PspGxVertex> triangles;
struct MovieVertex { u16 u, v; s16 x, y, z; };
std::vector<MovieVertex> sprites;
const void* moviePixels;
int movieFormat, movieStride, movieWrapU, movieWrapV, textureSwizzleMode;
int textureFunction, textureComponents;
u32 textureEnvironment;
bool recordMaterials;
struct MaterialDraw {
	u8 pass;
	GuRasterState raster;
	const void* pixels;
	int function, components;
};
std::vector<MaterialDraw> materialDraws;
u32 pictureResidentCalls;
u32 meshClockReads;
bool recordingPresentation;
bool recordingTextureReads;
bool recordingTransientReads;
struct QueuedTextureRead { const void* pixels; std::vector<u8> bytes; };
std::vector<QueuedTextureRead> queuedTextureReads;
std::vector<QueuedTextureRead> queuedTransientReads;
u32 displayVcount, vblankWaits, gpuRefreshes;
void* visibleBuffer;
void* pendingBuffer;
void* sdkDisplayBuffer;
void* sdkRenderBuffer;
GuSwapBuffersCallback swapCallback;
std::vector<int> presentationEvents;

bool pendingSwap;
void advanceScanout(u32 refreshes)
{
	displayVcount += refreshes;
	if (refreshes && pendingSwap) { visibleBuffer = pendingBuffer; pendingSwap = false; }
}

void transform(PspGxVertex& vertex, const ScePspFMatrix4& matrix)
{
	const f32* m = reinterpret_cast<const f32*>(&matrix);
	f32 x = vertex.x, y = vertex.y, z = vertex.z;
	vertex.x = m[0] * x + m[4] * y + m[8] * z + m[12];
	vertex.y = m[1] * x + m[5] * y + m[9] * z + m[13];
	vertex.z = m[2] * x + m[6] * y + m[10] * z + m[14];
}

void resetDraws()
{
	used = drawCalls = deferredDrawCalls = 0;
	sCachedDrawBatch = 0;
	sTransientUsed = sTransientPublished = 0;
	sState.guPositionMatrixValid = false;
	triangles.clear();
	sprites.clear();
	materialDraws.clear();
	modelMatrix = positionMatrix(sState.positionMatrices[sState.currentPositionMatrix]);
}

void resetState()
{
	memset(&sState, 0, sizeof(sState));
	sState.guInitialised = true;
	sState.transform3D = true;
	sState.currentColour = GU_RGBA(51, 102, 204, 170);
	for (u32 i = 0; i < 10; ++i) {
		Mtx& m = sState.positionMatrices[i];
		m[0][0] = 1.0f + i * 0.1f; m[0][1] = 0.2f; m[0][3] = i * 3.0f;
		m[1][0] = -0.3f; m[1][1] = 0.7f; m[1][3] = 4.0f;
		m[2][1] = 0.5f; m[2][2] = 0.8f; m[2][3] = -100.0f;
	}
}

void referenceList(const u8* input, const u8* end)
{
	while (input < end) {
		u8 command = *input++;
		if (!command) continue;
		u32 count = readBig16(input);
		GXBegin((GXPrimitive)(command & GX_OPCODE_MASK), GX_VTXFMT0, count);
		sState.verticesPretransformed = true;
		for (u32 i = 0; i < count; ++i) decodeMeshVertex(input);
		PspGXEnd();
	}
	assert(input == end);
}

void checkMeshCacheTags()
{
	for (u32 set = 0; set < 256; ++set) for (u32 way = 0; way < 8; ++way) {
		const auto& entry = sMeshCache[set][way];
		const auto& tag = sMeshCacheTags[set][way];
		if (!entry.storage) { assert(!tag.list && !tag.bytes); continue; }
		assert(tag.list == entry.list && tag.bytes == entry.listBytes);
		assert(meshCacheSet(tag.list) == set);
		assert(&meshCacheTag(sMeshCache[set][way]) == &tag);
	}
}

void equalVertex(const PspGxVertex& a, const PspGxVertex& b)
{
	if (a.colour != b.colour) fprintf(stderr,"Color mismatch: %08x expected %08x (draws %u, deferred %u, arena %u, batch %u)\n",a.colour,b.colour,drawCalls,deferredDrawCalls,sTransientUsed,sCachedDrawBatch);
	assert(a.colour == b.colour);
	if (a.u != b.u || a.v != b.v)
		fprintf(stderr, "UV mismatch: got %.9g,%.9g expected %.9g,%.9g (source %u, matrix %u, refreshes %llu)\n",
		        a.u, a.v, b.u, b.v, (u32)sState.texSource, sState.texMatrix, (unsigned long long)sTimings.texCoordRefreshes);
	assert(a.u == b.u && a.v == b.v);
	assert(fabsf(a.x - b.x) < 0.005f);
	assert(fabsf(a.y - b.y) < 0.005f);
	assert(fabsf(a.z - b.z) < 0.005f);
}

u32 compareList(const u8* input, u32 size)
{
	resetDraws();
	referenceList(input, input + size);
	std::vector<PspGxVertex> expected = triangles;
	u32 oldDraws = drawCalls;
	resetDraws();
	assert(drawMeshList(input, input + size));
	assert(drawCalls == 1);
	assert(triangles.size() == expected.size());
	for (u32 i = 0; i < triangles.size(); ++i) equalVertex(triangles[i], expected[i]);
	// A second submission exercises the persistent cache against the same
	// reference geometry, rather than merely checking that a cache hit occurred.
	resetDraws();
	assert(drawMeshList(input, input + size));
	assert(drawCalls == 1 && triangles.size() == expected.size());
	for (u32 i = 0; i < triangles.size(); ++i) equalVertex(triangles[i], expected[i]);
	// Consecutive cache hits must preserve command order and geometry while
	// only one in sixteen needs a direct SDK draw/stall update.
	if (sTimings.meshCacheHits && !expected.empty()) {
		u64 hits = sTimings.meshCacheHits;
		u64 refreshes = sTimings.texCoordRefreshes;
		u64 compiled = sTimings.compiledMeshDraws;
		resetDraws();
		for (u32 draw = 0; draw < 33; ++draw) {
			triangles.clear();
			assert(drawMeshList(input, input + size));
			assert(triangles.size() == expected.size());
			for (u32 i = 0; i < triangles.size(); ++i) equalVertex(triangles[i], expected[i]);
		}
		if (sTimings.meshCacheHits - hits == 33 && sTimings.texCoordRefreshes == refreshes) {
			assert(deferredDrawCalls == 30);
			assert(sTimings.compiledMeshDraws - compiled == (sState.transform3D ? 30 : 0));
		}
	}
	checkMeshCacheTags();
	return oldDraws;
}

void syntheticLists()
{
	resetState();
	f32 positions[][3] = {{0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0}, {-1, 0.5f, 1}};
	f32 uv[][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}, {0.5f, 0.5f}};
	GXSetVtxDesc(GX_VA_PNMTXIDX, GX_DIRECT);
	GXSetVtxDesc(GX_VA_POS, GX_INDEX16);
	GXSetVtxDesc(GX_VA_TEX0, GX_INDEX16);
	GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
	GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0);
	GXSetArray(GX_VA_POS, positions, sizeof(positions[0]));
	GXSetArray(GX_VA_TEX0, uv, sizeof(uv[0]));
	for (bool mixed : {false, true}) {
		std::vector<u8> list;
		for (GXPrimitive prim : {GX_TRIANGLESTRIP, GX_TRIANGLEFAN, GX_QUADS, GX_TRIANGLES}) {
			u8 count = prim == GX_TRIANGLES ? 3 : prim == GX_QUADS ? 4 : 5;
			list.insert(list.end(), {u8(prim), 0, count});
			for (u8 i = 0; i < count; ++i) {
				list.insert(list.end(), {u8(mixed ? (i % 3) * 3 : 6), 0, i, 0, i});
			}
			list.push_back(0);
		}
		assert(compareList(list.data(), list.size()) == 4);
		resetDraws();
		assert(!drawMeshList(list.data(), list.data() + list.size() - 2));
		assert(drawCalls == 0 && used == 0);
	}
	// Missing PNMTXIDX uses the selected GX matrix, including slots 8 and 9.
	GXSetVtxDesc(GX_VA_PNMTXIDX, GX_NONE);
	sState.currentPositionMatrix = 9;
	u8 list[] = {GX_TRIANGLES, 0, 3, 0, 0, 0, 0, 0, 1, 0, 1, 0, 2, 0, 2};
	compareList(list, sizeof(list));
}

void nativeStripParity()
{
	u32 cases = 0;
	for (bool skinned : {false, true}) for (bool shared : {false, true}) for (u32 a = 3; a <= 8; ++a)
	for (u32 b = 3; b <= 8; ++b) for (u32 c = 3; c <= 8; ++c) {
		clearMeshCache(); resetState();
		sState.texSource = GX_TG_TEX0;
		f32 positions[24][3];
		for (u32 i = 0; i < 24; ++i) {
			positions[i][0] = i % 4; positions[i][1] = i / 4; positions[i][2] = (i % 3) * 0.125f;
		}
		GXSetVtxDesc(GX_VA_PNMTXIDX, GX_DIRECT);
		GXSetVtxDesc(GX_VA_POS, GX_INDEX8);
		GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
		GXSetArray(GX_VA_POS, positions, sizeof(positions[0]));
		std::vector<u8> list;
		u32 vertex = 0, expanded = 0, joined = 0, optimized = 0;
		for (u32 count : {a,b,c}) {
			list.insert(list.end(), {GX_TRIANGLESTRIP,0,u8(count)});
			if (joined) joined += 2 + (joined & 1);
			joined += count; expanded += (count - 2) * 3;
			const u32 base = shared && vertex ? vertex - 2 : vertex;
			if (shared && optimized && !(optimized & 1)) optimized += count - 2;
			else {
				if (optimized) optimized += 2 + (optimized & 1);
				optimized += count;
			}
			for (u32 i = 0; i < count; ++i) {
				u32 source = base + i;
				list.insert(list.end(), {u8(skinned ? (source % 3) * 12 : 6),u8(source)});
			}
			vertex = base + count;
		}
		compareList(list.data(), list.size());
		auto* entry = findCachedMesh(list.data(), list.size());
		assert(entry && entry->indexCount == (joined < expanded ? optimized : expanded));
		assert(entry->drawPrimitive == (joined < expanded ? GU_TRIANGLE_STRIP : GU_TRIANGLES));
		assert(entry->indicesSaved == (joined < expanded ? expanded - optimized : 0));
		assert(entry->vertexSize == (skinned ? 32 : sizeof(PspGxVertex)));
		++cases;
	}
	// A strip can fit the GE's 16-bit count even when triangle expansion would
	// exceed it. This must remain a single native draw, including cached reuse.
	clearMeshCache(); resetState(); resetDraws();
	sState.texSource = GX_TG_TEX0;
	f32 positions[][3] = {{0,0,0},{1,0,0},{0,1,0}};
	GXSetVtxDesc(GX_VA_POS, GX_INDEX8);
	GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
	GXSetArray(GX_VA_POS, positions, sizeof(positions[0]));
	std::vector<u8> longStrip = {GX_TRIANGLESTRIP,u8(30000 >> 8),u8(30000)};
	for (u32 i = 0; i < 30000; ++i) longStrip.push_back(i % 3);
	compareList(longStrip.data(), longStrip.size());
	auto* entry = findCachedMesh(longStrip.data(), longStrip.size());
	assert(entry && entry->indexCount == 30000 && entry->drawPrimitive == GU_TRIANGLE_STRIP);
	assert(entry->indicesSaved == 59994);
	clearMeshCache();
	printf("Native PSP strips: %u rigid/skinned parity cases preserve triangle order and winding; 30,000-index strip stays batched\n", cases);
}

void sharedMeshVertices()
{
	// Inputs which initially produce identical UVs can diverge on later
	// frames. Welding must retain normal/UV/color/matrix/bone seams.
	for (bool skinned : {false, true}) for (u32 seam = 0; seam < 6; ++seam) {
		clearMeshCache(); resetState();
		f32 positions[9][3], normals[9][3], uv[9][2];
		u32 colours[9];
		for (u32 i = 0; i < 9; ++i) {
			positions[i][0] = i % 2; positions[i][1] = i / 2; positions[i][2] = i * 0.125f;
			normals[i][0] = i * 0.1f; normals[i][1] = 0.5f; normals[i][2] = 1;
			uv[i][0] = i * 0.125f; uv[i][1] = 0.25f;
			colours[i] = GU_RGBA(i * 17, 100, 200, 255);
		}
		GXSetVtxDesc(GX_VA_PNMTXIDX, GX_DIRECT);
		GXSetVtxDesc(GX_VA_TEX0MTXIDX, GX_DIRECT);
		for (GXAttr attr : {GX_VA_POS, GX_VA_NRM, GX_VA_CLR0, GX_VA_TEX0}) GXSetVtxDesc(attr, GX_INDEX8);
		GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
		GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_NRM, GX_NRM_XYZ, GX_F32, 0);
		GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0);
		GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0);
		GXSetArray(GX_VA_POS, positions, 12); GXSetArray(GX_VA_NRM, normals, 12);
		GXSetArray(GX_VA_CLR0, colours, 4); GXSetArray(GX_VA_TEX0, uv, 8);
		Mtx matrix = {{0,0,0,0},{0,0,0,0},{0,0,0,1}};
		GXLoadTexMtxImm(matrix, GX_TEXMTX0, GX_MTX3x4);
		GXLoadTexMtxImm(matrix, GX_TEXMTX1, GX_MTX3x4);
		GXSetTexCoordGen2(GX_TEXCOORD0, GX_TG_MTX3X4, GX_TG_NRM, GX_TEXMTX0, GX_FALSE, GX_PTIDENTITY);
		std::vector<u8> list;
		for (u32 strip = 0; strip < 3; ++strip) {
			list.insert(list.end(), {GX_TRIANGLESTRIP,0,4});
			for (u32 i = 0; i < 4; ++i) {
				u8 v = strip * 2 + i;
				u8 record[] = {u8(skinned ? (v % 2) * 12 : 6), GX_TEXMTX0, v,v,v,v};
				if (strip == 1 && i == 0) {
					if (seam == 1) record[3] = 8;
					if (seam == 2) record[4] = 8;
					if (seam == 3) record[5] = 8;
					if (seam == 4) record[1] = GX_TEXMTX1;
					if (seam == 5) record[0] = 27;
				}
				list.insert(list.end(), record, record + sizeof(record));
			}
		}
		if (!skinned && seam == 0) sMeshVertexEpoch = ~0U; // Epoch wrap cannot reuse stale records.
		compareList(list.data(), list.size());
		auto* entry = findCachedMesh(list.data(), list.size());
		assert(entry && entry->vertexCount == (seam ? 9 : 8));
		assert(entry->verticesSaved == (seam ? 3 : 4));
		assert(entry->indexCount == (seam ? 12 : 8));
		const u64 decoded = sTimings.decodedVertices;
		const u8* storage = entry->storage;
		std::vector<u8> original(storage, storage + entry->allocationBytes);
		for (u32 frame = 0; frame < 4; ++frame) {
			meshCacheGpuIdle();
			matrix[0][0] += 0.25f; matrix[1][1] += 0.125f;
			GXLoadTexMtxImm(matrix, GX_TEXMTX0, GX_MTX3x4);
			matrix[0][3] += 0.5f;
			GXLoadTexMtxImm(matrix, GX_TEXMTX1, GX_MTX3x4);
			sState.positionMatrices[4][0][3] += 1;
			compareList(list.data(), list.size());
			assert(sTimings.decodedVertices == decoded);
			assert(entry->storage == storage && !memcmp(storage, original.data(), original.size()));
		}
		normals[2][0] += 0.25f;
		compareList(list.data(), list.size());
		assert(sTimings.decodedVertices > decoded);
		assert(!memcmp(storage, original.data(), original.size()));
	}
	// Original repeated vertices within one primitive stay distinct, even
	// after a preceding primitive has populated the weld table.
	clearMeshCache(); resetState();
	f32 positions[][3] = {{0,0,0},{1,0,0},{0,1,0}};
	GXSetVtxDesc(GX_VA_POS, GX_INDEX8);
	GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
	GXSetArray(GX_VA_POS, positions, 12);
	sState.texSource = GX_TG_TEX0;
	u8 list[] = {GX_TRIANGLESTRIP,0,4,0,1,1,2, GX_TRIANGLESTRIP,0,4,0,1,1,2};
	compareList(list, sizeof(list));
	auto* entry = findCachedMesh(list, sizeof(list));
	assert(entry && entry->vertexCount == 5 && entry->verticesSaved == 3);
	clearMeshCache();
	printf("Shared PSP vertices: exact triangles across UV/normal/color/matrix/bone seams, animation, source edits, epoch wrap and original degenerates\n");
}

void meshCacheInvalidation()
{
	clearMeshCache();
	resetState();
	f32 positions[][3] = {{0,0,0},{1,0,0},{0,1,0}};
	f32 uv[][2] = {{0,0},{1,0},{0,1}};
	f32 normals[][3] = {{0,0,1},{0,1,0},{1,0,0}};
	u32 colours[] = {0xff102030,0x80405060,0x40708090};
	GXSetVtxDesc(GX_VA_POS, GX_INDEX8);
	GXSetVtxDesc(GX_VA_NRM, GX_INDEX8);
	GXSetVtxDesc(GX_VA_CLR0, GX_INDEX8);
	GXSetVtxDesc(GX_VA_TEX0, GX_INDEX8);
	GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
	GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_NRM, GX_NRM_XYZ, GX_F32, 0);
	GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0);
	GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0);
	GXSetArray(GX_VA_POS, positions, sizeof(positions[0]));
	GXSetArray(GX_VA_NRM, normals, sizeof(normals[0]));
	GXSetArray(GX_VA_CLR0, colours, sizeof(colours[0]));
	GXSetArray(GX_VA_TEX0, uv, sizeof(uv[0]));
	u8 list[] = {GX_TRIANGLES,0,3, 0,0,0,0, 1,1,1,1, 2,2,2,2};
	compareList(list, sizeof(list));
	u64 decoded = sTimings.decodedVertices;
	sState.positionMatrices[0][0][3] += 20;
	compareList(list, sizeof(list));
	assert(sTimings.decodedVertices == decoded); // GE matrix animation needs no conversion.
	positions[1][0] = 7; compareList(list, sizeof(list));
	uv[1][1] = 0.75f; compareList(list, sizeof(list));
	colours[2] = 0xaabbccdd; compareList(list, sizeof(list));
	list[3] = 2; compareList(list, sizeof(list));
	sState.currentPositionMatrix = 9; compareList(list, sizeof(list));
	GXSetTevColorIn(GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_C0, GX_CC_RASC, GX_CC_ZERO);
	GXSetTevColorOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_FALSE, GX_TEVPREV);
	GXSetTevColorS10(GX_TEVREG0, (GXColorS10){255,100,50,255}); compareList(list, sizeof(list));
	GXSetTevColorS10(GX_TEVREG0, (GXColorS10){50,100,255,255}); compareList(list, sizeof(list));
	Mtx reflection = {{0.5f,0,0,0.5f},{0,0.5f,0,0.5f},{0,0,0,1}};
	GXLoadTexMtxImm(reflection, GX_TEXMTX0, GX_MTX2x4);
	GXSetTexCoordGen2(GX_TEXCOORD0, GX_TG_MTX3X4, GX_TG_NRM, GX_TEXMTX0, GX_FALSE, GX_PTIDENTITY);
	compareList(list, sizeof(list));
	normals[0][0] = 0.5f; compareList(list, sizeof(list));
	reflection[0][3] = 0.25f;
	GXLoadTexMtxImm(reflection, GX_TEXMTX0, GX_MTX2x4); compareList(list, sizeof(list));
	// Pointer reuse with changed bytes and changed array bindings must miss.
	f32 replacement[][3] = {{2,3,4},{5,6,7},{8,9,10}};
	GXSetArray(GX_VA_POS, replacement, sizeof(replacement[0])); compareList(list, sizeof(list));
	meshCacheGpuIdle();
	compareList(list, sizeof(list));
	MeshCacheEntry* pinned = findCachedMesh(list, sizeof(list));
	assert(pinned && pinned->gpuEpoch == sMeshCacheEpoch);
	const u8* oldStorage = pinned->storage;
	std::vector<u8> oldBytes(oldStorage, oldStorage + pinned->allocationBytes);
	// Multiple changes before any GPU sync fill the associative set. The
	// fallback may draw uncached, but must not overwrite the pinned allocation.
	for (u32 i = 0; i < 8; ++i) {
		replacement[1][0] += 1;
		compareList(list, sizeof(list));
		assert(pinned->storage == oldStorage);
		assert(!memcmp(oldStorage, oldBytes.data(), oldBytes.size()));
	}
	meshCacheGpuIdle();
	compareList(list, sizeof(list));
	assert(findCachedMesh(list, sizeof(list)));
	assert(sMeshCacheBytes > 0 && sMeshCacheBytes <= kMeshCacheLimit);
	clearMeshCache();
	assert(sMeshCacheBytes == 0);
	checkMeshCacheTags();
}

void meshHeapPressure()
{
	clearMeshCache(); resetState(); resetDraws();
	sState.texSource = GX_TG_TEX0;
	f32 positions[][3] = {{0,0,0},{1,0,0},{0,1,0},{1,1,0}};
	GXSetVtxDesc(GX_VA_POS, GX_INDEX8);
	GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
	GXSetArray(GX_VA_POS, positions, sizeof(positions[0]));
	u8 a[] = {GX_TRIANGLES,0,3,0,1,2};
	u8 b[] = {GX_TRIANGLES,0,3,1,2,3};
	u8 c[] = {GX_TRIANGLES,0,3,0,2,3};
	assert(drawMeshList(a, a + sizeof(a)) && drawMeshList(b, b + sizeof(b)));
	meshCacheGpuIdle();
	assert(drawMeshList(a, a + sizeof(a))); // A stays pinned; B may be reclaimed.
	auto* pinned = findCachedMesh(a, sizeof(a));
	const u8* storage = pinned->storage;
	std::vector<u8> bytes(storage, storage + pinned->allocationBytes);
	u64 evictions = sTimings.meshMemoryEvictions;
	allocationFailures = 1;
	assert(drawMeshList(c, c + sizeof(c)));
	assert(findCachedMesh(c, sizeof(c)) && !findCachedMesh(b, sizeof(b)));
	assert(sTimings.meshMemoryEvictions == evictions + 1);
	assert(pinned->storage == storage && !memcmp(storage, bytes.data(), bytes.size()));
	// With every remaining entry pinned, failed allocation must draw uncached
	// and stop retrying, without freeing storage used by queued GPU commands.
	assert(drawMeshList(c, c + sizeof(c)));
	u64 failures = sTimings.meshStoreFailures;
	allocationFailures = 1;
	assert(drawMeshList(b, b + sizeof(b)));
	assert(sTimings.meshStoreFailures == failures + 1 && !findCachedMesh(b, sizeof(b)));
	assert(pinned->storage == storage && !memcmp(storage, bytes.data(), bytes.size()));
	assert(allocationFailures == 0);
	checkMeshCacheTags(); clearMeshCache();
	puts("PSP heap pressure: idle cache reclamation succeeds; pinned geometry survives and exhausted heaps fall back safely");
}

void sharedMeshArrays()
{
	clearMeshCache(); resetState();
	f32 positions[][3] = {{0,0,0},{1,0,0},{0,1,0}};
	GXSetVtxDesc(GX_VA_POS, GX_INDEX8);
	GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
	GXSetArray(GX_VA_POS, positions, sizeof(positions[0]));
	u8 list[] = {GX_TRIANGLES,0,3,0,1,2};
	u64 firstGeneration;
	{
		PikminPsp::MeshValidationScope scope;
		PikminPsp::validateMeshArray(GX_VA_POS, positions, sizeof(positions));
		compareList(list, sizeof(list));
		auto* entry = findCachedMesh(list, sizeof(list));
		assert(entry && entry->inputs[0].generation);
		firstGeneration = entry->inputs[0].generation;
		u64 decoded = sTimings.decodedVertices;
		sState.positionMatrices[0][0][3] += 4;
		compareList(list, sizeof(list));
		assert(sTimings.decodedVertices == decoded);
		// Nested scopes restore the outer bindings.
		{ PikminPsp::MeshValidationScope nested; assert(sMeshValidationScope == &nested); }
		assert(sMeshValidationScope == &scope);
	}
	assert(!sMeshValidationScope);
	positions[1][0] = 8;
	meshCacheGpuIdle();
	{
		PikminPsp::MeshValidationScope scope;
		PikminPsp::validateMeshArray(GX_VA_POS, positions, sizeof(positions));
		compareList(list, sizeof(list));
		auto* entry = findCachedMesh(list, sizeof(list));
		assert(entry && entry->inputs[0].generation != firstGeneration);
	}
	// Outside a validated model scope, direct writes still use byte snapshots.
	positions[2][1] = 5;
	meshCacheGpuIdle(); compareList(list, sizeof(list));
	positions[2][1] = 9;
	meshCacheGpuIdle(); compareList(list, sizeof(list));
	{
		PikminPsp::MeshValidationScope scope;
		// An undersized registration must not bypass checks for other vertices.
		PikminPsp::validateMeshArray(GX_VA_POS, positions, sizeof(positions[0]));
		meshCacheGpuIdle(); compareList(list, sizeof(list));
		positions[1][2] = 7;
		meshCacheGpuIdle(); compareList(list, sizeof(list));
	}
	clearMeshCache();
	assert(sMeshArrayBytes == 0);
}

void revisionedMeshes()
{
	clearMeshCache(); resetState();
	f32 positions[][3] = {{0,0,0},{1,0,0},{0,1,0}};
	GXSetVtxDesc(GX_VA_POS, GX_INDEX8);
	GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
	GXSetArray(GX_VA_POS, positions, sizeof(positions[0]));
	u8 list[] = {GX_TRIANGLES,0,3,0,1,2};
	u64 revision = PikminPsp::nextMeshRevision();
	{
		PikminPsp::MeshValidationScope scope;
		PikminPsp::bindMeshRevision(revision);
		compareList(list, sizeof(list));
		auto* entry = findCachedMesh(list, sizeof(list));
		assert(entry && entry->allocationBytes == kMeshCacheDataOffset + meshCacheAlignedSize(entry->nativeBytes) + kMeshCacheCommandBytes);
		assert(sMeshArrayBytes == 0); // No source snapshots allocated.
		u64 decoded = sTimings.decodedVertices;
		sState.positionMatrices[0][0][3] += 7;
		compareList(list, sizeof(list));
		assert(sTimings.decodedVertices == decoded);
		const u8* pinned = entry->storage;
		std::vector<u8> before(pinned, pinned + entry->allocationBytes);
		positions[1][0] = 8;
		PikminPsp::bindMeshRevision(PikminPsp::nextMeshRevision());
		compareList(list, sizeof(list));
		assert(sTimings.decodedVertices > decoded);
		assert(entry->storage == pinned && !memcmp(pinned, before.data(), before.size()));
		list[3] = 2;
		PikminPsp::bindMeshRevision(PikminPsp::nextMeshRevision());
		compareList(list, sizeof(list));
		// Same addresses reused by a new model must not reuse old geometry.
		positions[2][1] = 9;
		{
			PikminPsp::MeshValidationScope nested;
			PikminPsp::bindMeshRevision(PikminPsp::nextMeshRevision());
			compareList(list, sizeof(list));
		}
		assert(sMeshValidationScope == &scope);
	}
	// An unscoped draw cannot accept the revision-only cache entry.
	positions[1][1] = 4;
	compareList(list, sizeof(list));
	clearMeshCache();
	assert(PikminPsp::nextMeshRevision() > revision); // Lifetime IDs survive cache resets.
}

void animatedCachedMeshes()
{
	clearMeshCache(); resetState();
	f32 positions[][3] = {{0,0,0},{1,0,0},{0,1,0}};
	GXSetVtxDesc(GX_VA_PNMTXIDX, GX_DIRECT);
	GXSetVtxDesc(GX_VA_POS, GX_INDEX8);
	GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
	GXSetArray(GX_VA_POS, positions, sizeof(positions[0]));
	// Nonconsecutive slots, including the highest GX slot, must preserve
	// their mapping onto GE bones on both direct and deferred cache hits.
	u8 list[] = {GX_TRIANGLES,0,3, 0,0, 12,1, 27,2};
	sState.texSource = GX_TG_TEX0;
	compareList(list, sizeof(list));
	u64 decoded = sTimings.decodedVertices;
	for (u32 frame = 0; frame < 3; ++frame) {
		meshCacheGpuIdle();
		sState.positionMatrices[4][0][3] += 3;
		sState.positionMatrices[9][1][3] -= 2;
		compareList(list, sizeof(list));
		assert(sTimings.decodedVertices == decoded);
	}
	// Unversioned edits must still invalidate the complete weighted buffer.
	positions[1][0] += 2;
	compareList(list, sizeof(list));
	assert(sTimings.decodedVertices == decoded + 3);
	list[5] = 3;
	compareList(list, sizeof(list));
	assert(sTimings.decodedVertices == decoded + 6);
	clearMeshCache();
}

void meshMaterialVariants()
{
	clearMeshCache(); resetState();
	f32 positions[][3] = {{0,0,0},{1,0,0},{0,1,0}};
	GXSetVtxDesc(GX_VA_POS, GX_INDEX8);
	GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
	GXSetArray(GX_VA_POS, positions, sizeof(positions[0]));
	u8 list[] = {GX_TRIANGLES,0,3,0,1,2};
	PikminPsp::MeshValidationScope scope;
	PikminPsp::bindMeshRevision(PikminPsp::nextMeshRevision());
	Mtx projection = {{0.5f,0,0,0.5f},{0,0.5f,0,0.5f},{0,0,0,1}};
	u64 decoded = sTimings.decodedVertices;
	for (u32 frame = 0; frame < 20; ++frame) {
		// Animated projection precedes the ordinary material pass. It must
		// not replace that pass solely because both use the same list address.
		meshCacheGpuIdle();
		projection[0][3] += 0.125f;
		GXLoadTexMtxImm(projection, GX_TEXMTX0, GX_MTX3x4);
		GXSetTexCoordGen2(GX_TEXCOORD0, GX_TG_MTX3X4, GX_TG_POS, GX_TEXMTX0, GX_FALSE, GX_PTIDENTITY);
		compareList(list, sizeof(list));
		u64 afterProjection = sTimings.decodedVertices;
		// Updating an unrelated texture matrix must not invalidate this pass.
		GXLoadTexMtxImm(projection, GX_TEXMTX1, GX_MTX3x4);
		compareList(list, sizeof(list));
		assert(sTimings.decodedVertices == afterProjection);
		GXSetTexCoordGen2(GX_TEXCOORD0, GX_TG_MTX3X4, GX_TG_TEX0, GX_IDENTITY, GX_FALSE, GX_PTIDENTITY);
		compareList(list, sizeof(list));
		assert(sTimings.decodedVertices == afterProjection + (frame == 0 ? 3 : 0));
	}
	assert(sTimings.decodedVertices == decoded + 6); // Two geometry variants, regardless of matrix animation.
	// Nonzero uniform selectors use the packed single-matrix key too.
	GXSetTexCoordGen2(GX_TEXCOORD0, GX_TG_MTX3X4, GX_TG_POS, GX_TEXMTX1, GX_FALSE, GX_PTIDENTITY);
	compareList(list, sizeof(list));
	decoded = sTimings.decodedVertices;
	projection[1][3] += 0.5f;
	GXLoadTexMtxImm(projection, GX_TEXMTX0, GX_MTX3x4);
	compareList(list, sizeof(list));
	assert(sTimings.decodedVertices == decoded);
	GXLoadTexMtxImm(projection, GX_TEXMTX1, GX_MTX3x4);
	compareList(list, sizeof(list));
	assert(sTimings.decodedVertices == decoded);
	// Per-vertex selectors still require every selectable texture matrix.
	GXSetVtxDesc(GX_VA_TEX0MTXIDX, GX_DIRECT);
	u8 selected[] = {GX_TRIANGLES,0,3, GX_TEXMTX0,0, GX_TEXMTX1,1, GX_TEXMTX0,2};
	compareList(selected, sizeof(selected));
	decoded = sTimings.decodedVertices;
	projection[0][3] += 0.5f;
	GXLoadTexMtxImm(projection, GX_TEXMTX1, GX_MTX3x4);
	compareList(selected, sizeof(selected));
	assert(sTimings.decodedVertices == decoded);
	clearMeshCache();
}

void animatedTexCoordMeshes()
{
	u64 conversions = 0, refreshes = sTimings.texCoordRefreshes;
	for (bool skinned : {false, true}) for (bool selected : {false, true})
	for (GXTexGenSrc source : {GX_TG_POS, GX_TG_NRM}) for (bool projected : {false, true}) {
		clearMeshCache(); resetState();
		f32 positions[][3] = {{1,2,3},{4,5,6},{7,8,9}};
		f32 normals[][3] = {{0,0,1},{0,1,0},{1,0,0}};
		GXSetVtxDesc(GX_VA_PNMTXIDX, GX_DIRECT);
		GXSetVtxDesc(GX_VA_TEX0MTXIDX, selected ? GX_DIRECT : GX_NONE);
		GXSetVtxDesc(GX_VA_POS, GX_INDEX16);
		GXSetVtxDesc(GX_VA_NRM, GX_INDEX16);
		GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
		GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_NRM, GX_NRM_XYZ, GX_F32, 0);
		GXSetArray(GX_VA_POS, positions, sizeof(positions[0]));
		GXSetArray(GX_VA_NRM, normals, sizeof(normals[0]));
		std::vector<u8> list = {GX_TRIANGLES,0,3};
		for (u8 i = 0; i < 3; ++i) {
			list.push_back(skinned ? (i == 2 ? 27 : i * 12) : 6);
			if (selected) list.push_back(i == 2 ? GX_IDENTITY : GX_TEXMTX0 + i * 3);
			list.insert(list.end(), {0,i,0,i});
		}
		Mtx matrix = {{0.5f,0.25f,0,0.5f},{0,0.5f,0.25f,0.5f},{0,0,0,1}};
		GXLoadTexMtxImm(matrix, GX_TEXMTX0, GX_MTX3x4);
		GXLoadTexMtxImm(matrix, GX_TEXMTX1, GX_MTX3x4);
		GXSetTexCoordGen2(GX_TEXCOORD0, projected ? GX_TG_MTX3X4 : GX_TG_MTX2X4,
		                 source, GX_TEXMTX0, GX_FALSE, GX_PTIDENTITY);
		u64 decoded = sTimings.decodedVertices;
		compareList(list.data(), list.size());
		conversions += sTimings.decodedVertices - decoded;
		assert(sTimings.decodedVertices == decoded + 3);
		auto* entry = findCachedMesh(list.data(), list.size());
		assert(entry && !findCachedMesh(list.data(), list.size() - 1));
		const u8* storage = entry->storage;
		std::vector<u8> original(storage, storage + entry->allocationBytes);
		for (u32 frame = 0; frame < 20; ++frame) {
			meshCacheGpuIdle();
			matrix[0][3] += 0.0625f;
			matrix[1][0] -= 0.03125f;
			matrix[2][3] = frame % 3 == 0 ? 0.0f : 0.5f; // Projective division and zero-q handling.
			GXLoadTexMtxImm(matrix, GX_TEXMTX0, GX_MTX3x4);
			matrix[1][3] += 0.125f;
			GXLoadTexMtxImm(matrix, GX_TEXMTX1, GX_MTX3x4);
			sState.positionMatrices[9][0][3] += 1;
			u64 compiled = sTimings.compiledMeshDraws;
			compareList(list.data(), list.size());
			assert(sTimings.compiledMeshDraws == compiled); // Refreshed vertices are transient.
			assert(sTimings.decodedVertices == decoded + 3);
			assert(entry->storage == storage && !memcmp(storage, original.data(), original.size()));
			assert(entry->gpuEpoch == sMeshCacheEpoch); // Persistent indices remain GPU-pinned.
		}
		// Real source edits still require conversion, even after a matrix-only hit.
		if (source == GX_TG_NRM) normals[1][0] += 0.5f;
		else positions[1][0] += 0.5f;
		compareList(list.data(), list.size());
		assert(sTimings.decodedVertices == decoded + 6);
		assert(!memcmp(storage, original.data(), original.size()));
		clearMeshCache(); checkMeshCacheTags();
	}
	printf("Animated projection/reflection: %llu initial conversions across 16 variants; %llu UV refresh draws without geometry rebuilds\n",
	       (unsigned long long)conversions, (unsigned long long)(sTimings.texCoordRefreshes - refreshes));
	// Auxiliary UV inputs must not turn a previously supported large mesh
	// into a per-primitive fallback merely because they exceed the GU list.
	clearMeshCache(); resetState(); resetDraws();
	f32 positions[][3] = {{1,2,3},{4,5,6},{7,8,9}};
	GXSetVtxDesc(GX_VA_PNMTXIDX, GX_DIRECT);
	GXSetVtxDesc(GX_VA_POS, GX_INDEX8);
	GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
	GXSetArray(GX_VA_POS, positions, sizeof(positions[0]));
	// Byte weights let the old 30,000-vertex fixture fit its UV inputs now.
	// Keep this case beyond the GU list budget to exercise the fallback.
	const u32 largeVertexCount = 45000;
	std::vector<u8> large = {GX_TRIANGLES, u8(largeVertexCount >> 8), u8(largeVertexCount)};
	for (u32 i = 0; i < largeVertexCount; ++i) large.insert(large.end(), {u8((i & 1) * 3), u8(i % 3)});
	Mtx matrix = {{0.5f,0,0,0.5f},{0,0.5f,0,0.5f},{0,0,0,1}};
	GXLoadTexMtxImm(matrix, GX_TEXMTX0, GX_MTX3x4);
	GXSetTexCoordGen2(GX_TEXCOORD0, GX_TG_MTX2X4, GX_TG_POS, GX_TEXMTX0, GX_FALSE, GX_PTIDENTITY);
	assert(drawMeshList(large.data(), large.data() + large.size()));
	auto* entry = findCachedMesh(large.data(), large.size());
	assert(entry && !entry->hasTexCoordInputs && entry->vertexCount == largeVertexCount);
	matrix[0][3] += 1;
	GXLoadTexMtxImm(matrix, GX_TEXMTX0, GX_MTX3x4);
	assert(!findCachedMesh(large.data(), large.size())); // Full validation remains for this path.
	checkMeshCacheTags(); clearMeshCache();
}

void nativePositionTextureGeneration()
{
	clearMeshCache(); resetState();
	const u32 count = 12000;
	std::vector<std::array<f32,3>> positions(count);
	std::vector<u8> list = {GX_TRIANGLES,u8(count >> 8),u8(count)};
	for (u32 i = 0; i < count; ++i) {
		positions[i] = {f32(i)*0.03125f, f32(i%37)*0.125f, f32(i%19)*-0.25f};
		list.insert(list.end(), {6,u8(i >> 8),u8(i)});
	}
	GXSetVtxDesc(GX_VA_PNMTXIDX, GX_DIRECT);
	GXSetVtxDesc(GX_VA_POS, GX_INDEX16);
	GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
	GXSetArray(GX_VA_POS, positions.data(), sizeof(positions[0]));
	sState.textureEnabled = true;
	Mtx matrix = {{0.5f,0.25f,0,0.5f},{0,0.5f,0.25f,0.5f},{0.125f,0.25f,0.5f,-3}};
	GXLoadTexMtxImm(matrix, GX_TEXMTX1, GX_MTX3x4);
	GXSetTexCoordGen2(GX_TEXCOORD0, GX_TG_MTX2X4, GX_TG_POS, GX_TEXMTX1, GX_FALSE, GX_PTIDENTITY);
	compareList(list.data(), list.size());
	auto* entry = findCachedMesh(list.data(), list.size());
	assert(entry && entry->vertexCount == count);
	const u8* storage = entry->storage;
	std::vector<u8> original(storage, storage+entry->allocationBytes);
	u64 decoded = sTimings.decodedVertices, refreshes = sTimings.texCoordRefreshes;
	u64 generated = sTimings.positionTexGenDraws;
	for (u32 frame = 0; frame < 12; ++frame) {
		meshCacheGpuIdle();
		matrix[0][3] += 0.0625f; matrix[1][0] -= 0.03125f;
		// DGX loads a 3x4 projection matrix but uses a 2x4 generator. Its
		// varying third row must have no effect on either generated UV.
		matrix[2][3] += 0.25f;
		GXLoadTexMtxImm(matrix, GX_TEXMTX1, GX_MTX3x4);
		sState.positionMatrices[2][0][3] += 2;
		resetDraws(); referenceList(list.data(),list.data()+list.size());
		std::vector<PspGxVertex> expected = triangles;
		resetDraws();
		for (u32 draw = 0; draw < 3; ++draw) {
			triangles.clear();
			assert(drawMeshList(list.data(),list.data()+list.size()));
			assert(textureMappingMode == GU_TEXTURE_MATRIX && textureProjectionSource == GU_POSITION);
			assert(triangles.size() == expected.size());
			for (u32 i = 0; i < triangles.size(); ++i) equalVertex(triangles[i],expected[i]);
		}
		assert(sTransientUsed == 0 && sTimings.texCoordRefreshes == refreshes);
		assert(entry->storage == storage && !memcmp(storage,original.data(),original.size()));
	}
	assert(sTimings.decodedVertices == decoded && sTimings.positionTexGenDraws == generated+36);
	// Ordinary immediate UI/effect draws must switch away from projection
	// mode, even when their vertex coordinates have not changed.
	PspGxVertex ordinary[] = {{0.25f,0.5f,0xffffffff,1,2,3},{0.5f,0.75f,0xffffffff,4,5,6},{1,0,0xffffffff,7,8,9}};
	triangles.clear(); submitVertices(ordinary,3,GU_TRIANGLES);
	assert(textureMappingMode == GU_TEXTURE_COORDS && triangles.size() == 3);
	for (u32 i = 0; i < 3; ++i) assert(triangles[i].u == ordinary[i].u && triangles[i].v == ordinary[i].v);
	// Material overlays restore both the mapping mode and texture matrix.
	assert(drawMeshList(list.data(),list.data()+list.size()));
	GuRasterState saved = sState.raster;
	setGuTextureMapping(GU_TEXTURE_COORDS,GU_POSITION);
	Mtx changed = {{1,0,0,7},{0,1,0,8},{0,0,0,1}};
	setGuTextureGenerationMatrix(changed);
	restoreMaterialRaster(saved);
	assert(textureMappingMode == GU_TEXTURE_MATRIX);
	ScePspFMatrix4 expectedMatrix = positionMatrix(saved.textureGenerationMatrix);
	assert(!memcmp(&textureGenerationMatrix,&expectedMatrix,sizeof(expectedMatrix)));
	// Affine 3x4 generation and the legacy zero-q case are also exact.
	for (f32 q : {1.0f,0.0f,1e-9f}) {
		matrix[2][0] = matrix[2][1] = matrix[2][2] = 0; matrix[2][3] = q;
		GXLoadTexMtxImm(matrix,GX_TEXMTX1,GX_MTX3x4);
		GXSetTexCoordGen2(GX_TEXCOORD0,GX_TG_MTX3X4,GX_TG_POS,GX_TEXMTX1,GX_FALSE,GX_PTIDENTITY);
		assert(hardwarePositionTexGen(false));
		const u8 small[] = {GX_TRIANGLES,0,3,6,0,0,6,0,1,6,0,2};
		compareList(small,sizeof(small));
	}
	// Projective division, mixed matrices, and skinned or 2D vertices retain
	// their existing CPU path. Check the projective zero-crossing output.
	matrix[2][0] = 0.5f; matrix[2][3] = 0;
	GXLoadTexMtxImm(matrix,GX_TEXMTX1,GX_MTX3x4);
	assert(!hardwarePositionTexGen(false));
	const u8 small[] = {GX_TRIANGLES,0,3,6,0,0,6,0,1,6,0,2};
	compareList(small,sizeof(small));
	matrix[2][0] = 0; matrix[2][3] = 0.5f;
	GXLoadTexMtxImm(matrix,GX_TEXMTX1,GX_MTX3x4);
	compareList(small,sizeof(small));
	GXSetTexCoordGen2(GX_TEXCOORD0,GX_TG_MTX2X4,GX_TG_POS,GX_TEXMTX1,GX_FALSE,GX_PTIDENTITY);
	assert(!hardwarePositionTexGen(true));
	sState.transform3D = false; assert(!hardwarePositionTexGen(false)); sState.transform3D = true;
	sState.normalTextureByPosition = true; assert(!hardwarePositionTexGen(false)); sState.normalTextureByPosition = false;
	GXSetVtxDesc(GX_VA_TEX0MTXIDX,GX_DIRECT); assert(!hardwarePositionTexGen(false));
	const u8 selected[] = {GX_TRIANGLES,0,3,6,GX_TEXMTX1,0,0,6,GX_IDENTITY,0,1,6,GX_TEXMTX1,0,2};
	compareList(selected,sizeof(selected));
	clearMeshCache();
	puts("Native position texture generation: 12,000 animated vertices, no UV refresh/copy, projection and UI/material restoration verified");
}

void nativeUvTextureGeneration()
{
	for (bool skinned : {false,true}) for (GXTexGenSrc source : {GX_TG_TEX0,GX_TG_TEX1}) {
		clearMeshCache(); resetState();
		const u32 count = 12000;
		std::vector<std::array<f32,3>> positions(count);
		std::vector<std::array<f32,2>> uv[2] = {std::vector<std::array<f32,2>>(count),std::vector<std::array<f32,2>>(count)};
		std::vector<u8> list = {GX_TRIANGLES,u8(count >> 8),u8(count)};
		for (u32 i = 0; i < count; ++i) {
			positions[i] = {f32(i)*0.03125f,f32(i%37)*0.125f,f32(i%19)*-0.25f};
			uv[0][i] = {f32(i%7)*0.25f,f32(i%13)*0.125f};
			uv[1][i] = {f32(i%17)*-0.25f,f32(i%23)*0.5f};
			list.insert(list.end(), {u8(skinned ? i%3*3 : 6),u8(i >> 8),u8(i),u8(i >> 8),u8(i),u8(i >> 8),u8(i)});
		}
		GXSetVtxDesc(GX_VA_PNMTXIDX,GX_DIRECT); GXSetVtxDesc(GX_VA_POS,GX_INDEX16);
		GXSetVtxAttrFmt(GX_VTXFMT0,GX_VA_POS,GX_POS_XYZ,GX_F32,0);
		GXSetArray(GX_VA_POS,positions.data(),sizeof(positions[0]));
		for (u32 i = 0; i < 2; ++i) {
			GXSetVtxDesc(GXAttr(GX_VA_TEX0+i),GX_INDEX16);
			GXSetVtxAttrFmt(GX_VTXFMT0,GXAttr(GX_VA_TEX0+i),GX_TEX_ST,GX_F32,0);
			GXSetArray(GXAttr(GX_VA_TEX0+i),uv[i].data(),sizeof(uv[i][0]));
		}
		sState.textureEnabled = true;
		Mtx matrix = {{0.5f,0.25f,0,0.5f},{-0.25f,0.5f,0,0.5f},{0.125f,0.25f,0.5f,-3}};
		GXLoadTexMtxImm(matrix,GX_TEXMTX2,GX_MTX3x4);
		GXSetTexCoordGen2(GX_TEXCOORD0,GX_TG_MTX2X4,source,GX_TEXMTX2,GX_FALSE,GX_PTIDENTITY);
		compareList(list.data(),list.size());
		auto* entry = findCachedMesh(list.data(),list.size());
		assert(entry && entry->rawTexCoords && entry->hasTexCoordInputs && entry->vertexCount == count);
		const u8* storage = entry->storage;
		std::vector<u8> original(storage,storage+entry->allocationBytes);
		u64 decoded = sTimings.decodedVertices, refreshes = sTimings.texCoordRefreshes;
		u64 generated = sTimings.uvTexGenDraws;
		for (u32 frame = 0; frame < 12; ++frame) {
			meshCacheGpuIdle();
			matrix[0][3] += 0.0625f; matrix[1][0] -= 0.03125f; matrix[2][3] += 0.25f;
			GXLoadTexMtxImm(matrix,GX_TEXMTX2,GX_MTX3x4);
			sState.positionMatrices[0][0][3] += 2; sState.positionMatrices[2][0][3] -= 1;
			resetDraws(); referenceList(list.data(),list.data()+list.size());
			std::vector<PspGxVertex> expected = triangles;
			resetDraws();
			for (u32 draw = 0; draw < 3; ++draw) {
				triangles.clear(); assert(drawMeshList(list.data(),list.data()+list.size()));
				assert(textureMappingMode == GU_TEXTURE_MATRIX && textureProjectionSource == GU_UV);
				assert(triangles.size() == expected.size());
				for (u32 i = 0; i < triangles.size(); ++i) equalVertex(triangles[i],expected[i]);
			}
			assert(sTransientUsed == 0 && sTimings.texCoordRefreshes == refreshes);
			assert(entry->storage == storage && !memcmp(storage,original.data(),original.size()));
		}
		assert(sTimings.decodedVertices == decoded && sTimings.uvTexGenDraws == generated+36);
		// A matrix may cross from affine to projective and back while the same
		// cached raw stream is live. Both fallbacks must generate UVs, including
		// a matrix matching the original cache key and zero-q vertices.
		const u8 small[] = {GX_TRIANGLES,0,3,0,0,0,0,0,0,0,3,0,1,0,1,0,1,0,0,2,0,2,0,2};
		matrix[2][0] = matrix[2][1] = matrix[2][2] = 0; matrix[2][3] = 1;
		GXLoadTexMtxImm(matrix,GX_TEXMTX2,GX_MTX3x4);
		GXSetTexCoordGen2(GX_TEXCOORD0,GX_TG_MTX3X4,source,GX_TEXMTX2,GX_FALSE,GX_PTIDENTITY);
		compareList(small,sizeof(small));
		auto* smallEntry = findCachedMesh(small,sizeof(small)); assert(smallEntry && smallEntry->rawTexCoords);
		for (f32 q : {0.5f,0.0f,1.0f}) {
			matrix[2][0] = q == 0 ? 0.5f : 0; matrix[2][3] = q;
			GXLoadTexMtxImm(matrix,GX_TEXMTX2,GX_MTX3x4);
			compareList(small,sizeof(small));
			assert(findCachedMesh(small,sizeof(small)) == smallEntry);
			assert(textureMappingMode == (q == 1 ? GU_TEXTURE_MATRIX : GU_TEXTURE_COORDS));
		}
		// Raw UVs also restore correctly after texture disable and source edits.
		sState.transform3D = false; compareList(small,sizeof(small));
		assert(textureMappingMode == GU_TEXTURE_COORDS && findCachedMesh(small,sizeof(small)) == smallEntry);
		sState.transform3D = true; compareList(small,sizeof(small));
		assert(textureMappingMode == GU_TEXTURE_MATRIX && findCachedMesh(small,sizeof(small)) == smallEntry);
		sState.textureEnabled = false; compareList(small,sizeof(small)); sState.textureEnabled = true;
		uv[source-GX_TG_TEX0][1][0] += 0.5f; compareList(small,sizeof(small));
		assert(findCachedMesh(small,sizeof(small)) != smallEntry);
		clearMeshCache();
	}
	puts("Native UV texture generation: 12,000 animated vertices across rigid/skinned and independent UV streams; zero warm-frame copies; projective fallback and source edits verified");
}

void nativeNormalTextureGeneration()
{
	for (bool byPosition : {false,true}) for (bool nbt : {false,true}) {
		clearMeshCache(); resetState();
		const u32 count = 12000;
		std::vector<std::array<f32,3>> positions(count), normals(count);
		std::vector<u8> list = {GX_TRIANGLES,u8(count >> 8),u8(count)};
		for (u32 i = 0; i < count; ++i) {
			positions[i] = {f32(i)*0.03125f,f32(i%37)*0.125f,f32(i%19)*-0.25f};
			// Preserve non-unit and zero normals; GU_NORMAL must not normalize.
			normals[i] = {f32(i%7)*-0.25f,f32(i%13)*0.125f,f32(i%5)*0.5f};
			list.insert(list.end(),{6,u8(i>>8),u8(i),u8(i>>8),u8(i)});
		}
		GXAttr normalAttr = nbt ? GX_VA_NBT : GX_VA_NRM;
		GXSetVtxDesc(GX_VA_PNMTXIDX,GX_DIRECT); GXSetVtxDesc(GX_VA_POS,GX_INDEX16);
		GXSetVtxDesc(normalAttr,GX_INDEX16);
		GXSetVtxAttrFmt(GX_VTXFMT0,GX_VA_POS,GX_POS_XYZ,GX_F32,0);
		GXSetVtxAttrFmt(GX_VTXFMT0,normalAttr,GX_NRM_XYZ,GX_F32,0);
		GXSetArray(GX_VA_POS,positions.data(),sizeof(positions[0]));
		GXSetArray(normalAttr,normals.data(),sizeof(normals[0]));
		Mtx matrix = {{0.5f,0.25f,0.125f,0.5f},{-0.25f,0.5f,-0.125f,0.5f},{0,0,0,1}};
		Mtx unused = {{1,0,0,7},{0,1,0,8},{0,0,0,1}};
		GXLoadTexMtxImm(unused,GX_TEXMTX0,GX_MTX3x4);
		u32 selector = byPosition ? GX_TEXMTX2 : GX_TEXMTX0;
		GXLoadTexMtxImm(matrix,selector,GX_MTX3x4);
		GXSetTexCoordGen2(GX_TEXCOORD0,GX_TG_MTX3X4,GX_TG_NRM,GX_TEXMTX0,GX_FALSE,GX_PTIDENTITY);
		sState.normalTextureByPosition = byPosition; sState.textureEnabled = true;
		compareList(list.data(),list.size());
		auto* entry = findCachedMesh(list.data(),list.size());
		assert(entry && entry->vertexSize == sizeof(PspGxNormalVertex) && !entry->hasTexCoordInputs);
		assert(entry->nativeBytes == count*(sizeof(PspGxNormalVertex)+sizeof(u16)));
		assert(entry->nativeBytes < count*(sizeof(PspGxVertex)+sizeof(MeshTexCoordInput)+sizeof(u16)));
		const u8* storage = entry->storage;
		std::vector<u8> original(storage,storage+entry->allocationBytes);
		u64 decoded = sTimings.decodedVertices, refreshes = sTimings.texCoordRefreshes;
		u64 generated = sTimings.normalTexGenDraws;
		for (u32 frame = 0; frame < 12; ++frame) {
			meshCacheGpuIdle();
			matrix[0][3] += 0.0625f; matrix[1][0] -= 0.03125f;
			GXLoadTexMtxImm(matrix,selector,GX_MTX3x4);
			sState.positionMatrices[2][0][3] += 2;
			resetDraws(); referenceList(list.data(),list.data()+list.size());
			std::vector<PspGxVertex> expected = triangles;
			resetDraws();
			for (u32 draw = 0; draw < 3; ++draw) {
				triangles.clear(); assert(drawMeshList(list.data(),list.data()+list.size()));
				assert(textureMappingMode == GU_TEXTURE_MATRIX && textureProjectionSource == GU_NORMAL);
				assert(triangles.size() == expected.size());
				for (u32 i = 0; i < triangles.size(); ++i) equalVertex(triangles[i],expected[i]);
			}
			assert(sTransientUsed == 0 && sTimings.texCoordRefreshes == refreshes);
			assert(entry->storage == storage && !memcmp(storage,original.data(),original.size()));
		}
		assert(sTimings.decodedVertices == decoded && sTimings.normalTexGenDraws == generated+36);
		const u8 small[] = {GX_TRIANGLES,0,3,6,0,0,0,0,6,0,1,0,1,6,0,2,0,2};
		compareList(small,sizeof(small));
		auto* smallEntry = findCachedMesh(small,sizeof(small));
		assert(smallEntry && smallEntry->vertexSize == sizeof(PspGxNormalVertex));
		for (f32 q : {0.5f,0.0f,1.0f}) {
			matrix[2][0] = q == 0 ? 0.5f : 0; matrix[2][3] = q;
			GXLoadTexMtxImm(matrix,selector,GX_MTX3x4);
			compareList(small,sizeof(small));
			assert(findCachedMesh(small,sizeof(small)) == smallEntry);
			assert(textureMappingMode == (q == 1 ? GU_TEXTURE_MATRIX : GU_TEXTURE_COORDS));
		}
		sState.transform3D = false; compareList(small,sizeof(small)); sState.transform3D = true;
		sState.textureEnabled = false; compareList(small,sizeof(small)); sState.textureEnabled = true;
		compareList(small,sizeof(small)); assert(findCachedMesh(small,sizeof(small)) == smallEntry);
		normals[1][0] += 0.5f; compareList(small,sizeof(small)); assert(findCachedMesh(small,sizeof(small)) != smallEntry);
		// Bones transform normal attributes on GE. Keep mixed-bone and matrix
		// selector streams on the established CPU path to avoid double rotation.
		const u8 mixed[] = {GX_TRIANGLES,0,3,0,0,0,0,0,6,0,1,0,1,0,0,2,0,2};
		compareList(mixed,sizeof(mixed));
		assert(findCachedMesh(mixed,sizeof(mixed))->vertexSize == sizeof(PspGxSkinnedVertex));
		GXSetVtxDesc(GX_VA_TEX0MTXIDX,GX_DIRECT);
		const u8 selected[] = {GX_TRIANGLES,0,3,6,GX_TEXMTX0,0,0,0,0,6,GX_TEXMTX2,0,1,0,1,6,GX_IDENTITY,0,2,0,2};
		compareList(selected,sizeof(selected));
		assert(findCachedMesh(selected,sizeof(selected))->vertexSize == sizeof(PspGxVertex));
		clearMeshCache();
	}
	puts("Native normal texture generation: 12,000 animated vertices, 36-byte streams replace 40-byte vertex/input pairs; non-unit normals, rigid matrix slots, NBT, projective/2D/bone/selector fallbacks verified");
}

void movieFrame()
{
	resetState(); resetDraws();
	static u16 pixels[512 * 512];
	PikminPsp::drawMovieFrame(pixels, 360, 270, 512);
	assert(drawCalls == 0); // No commands outside an active frame.
	sState.listOpen = true;
	PikminPsp::drawMovieFrame(pixels, 360, 270, 512);
	assert(drawCalls == 6 && sprites.size() == 12);
	assert(moviePixels == pixels && movieFormat == GU_PSM_5650 && movieStride == 512);
	assert(movieWrapU == GU_CLAMP && movieWrapV == GU_CLAMP);
	for (u32 i = 0; i < sprites.size(); i += 2) {
		const auto& a = sprites[i]; const auto& b = sprites[i + 1];
		assert(a.u == i / 2 * 64 && b.u == MIN(a.u + 64, 360));
		assert(a.v == 0 && b.v == 270);
		assert(a.x == a.u + 60 && b.x == b.u + 60);
		assert(a.y == 1 && b.y == 271 && a.z == 0 && b.z == 0);
	}
	sState.listOpen = false;
}

struct Reader {
	std::vector<u8> data;
	u32 pos = 0;
	u32 read32() { const u8* p = data.data() + pos; pos += 4; assert(pos <= data.size()); return readBig32(p); }
	u16 read16() { const u8* p = data.data() + pos; pos += 2; assert(pos <= data.size()); return readBig16(p); }
	f32 readFloat() { u32 bits = read32(); f32 value; memcpy(&value, &bits, 4); return value; }
	void align() { pos = (pos + 31) & ~31U; }
};

struct ModelDraw { const u8* list; u32 bytes; PspGxState state; u32 arrayBytes[GX_VA_MAX_ATTR]; };
struct RecordedModel {
	std::vector<u8> data;
	std::vector<std::array<f32,3>> positions, normals;
	std::vector<std::array<f32,2>> uv[8];
	std::vector<u32> colours;
	std::vector<ModelDraw> draws;
};
std::vector<RecordedModel> recordedModels;

void benchmarkModels(const std::vector<ModelDraw>& modelDraws)
{
	// Replay entire model frames, so the benchmark exposes capacity misses
	// instead of repeatedly warming only one draw in an otherwise empty cache.
	recordGeometry = false;
	double milliseconds[2];
	for (bool cached : {false, true}) {
		clearMeshCache();
		const u64 revision = PikminPsp::nextMeshRevision();
		u64 beforeDecoded = 0, beforeHits = 0, beforeSaved = 0, beforeWelded = 0, beforeVertices = 0;
		u32 beforeSubmitted = 0;
		std::chrono::steady_clock::time_point start;
		for (u32 frame = 0; frame < 13; ++frame) {
			meshCacheGpuIdle();
			if (frame == 1) {
				start = std::chrono::steady_clock::now();
				beforeDecoded = sTimings.decodedVertices; beforeHits = sTimings.meshCacheHits;
				beforeSaved = sTimings.stripIndicesSaved; beforeSubmitted = sDebugVertexCount;
				beforeWelded = sTimings.weldedVerticesSaved; beforeVertices = sTimings.cachedVertices;
			}
			PikminPsp::MeshValidationScope validation;
			PikminPsp::bindMeshRevision(revision);
			for (const auto& draw : modelDraws) {
				sState = draw.state; resetDraws();
				assert(drawMeshList(draw.list, draw.list + draw.bytes, cached));
			}
		}
		milliseconds[cached] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() / 12;
		printf("  %s: native conversion %.3f ms/frame, decoded %.0f, cache hits %.0f, cache bytes %u\n",
		       cached ? "cached" : "uncached", milliseconds[cached],
		       (sTimings.decodedVertices - beforeDecoded) / 12.0, (sTimings.meshCacheHits - beforeHits) / 12.0, sMeshCacheBytes);
		printf("  mesh indices %.0f/frame, saved %.0f/frame through native strips\n",
		       (u32)(sDebugVertexCount - beforeSubmitted) / 12.0, (sTimings.stripIndicesSaved - beforeSaved) / 12.0);
		printf("  shared vertices saved %.0f/frame, stored vertices %.0f/frame\n",
		       (sTimings.weldedVerticesSaved - beforeWelded) / 12.0,
		       (cached ? sTimings.cachedVertices - beforeVertices : sTimings.decodedVertices - beforeDecoded) / 12.0);
	}
	printf("  native conversion ratio: %.2fx (not PSP FPS)\n", milliseconds[0] / milliseconds[1]);
	recordGeometry = true;
	clearMeshCache();
}

void nativeMapUvAnimation(const std::vector<ModelDraw>& draws)
{
	clearMeshCache();
	u32 tested = 0;
	for (const auto& draw : draws) {
		sState = draw.state;
		// The recorded metadata is not the current mock GE state. Force the
		// first reference draw to establish its mapping/matrix explicitly.
		sState.raster = {};
		if (sState.attributes[GX_VA_TEX1].source == GX_NONE) continue;
		// Practice/Forest secondary material stages use TEX1 with a 2x4
		// animated matrix. Replay those real FIFO indices and UV arrays.
		Mtx matrix = {{0.5f,0.25f,0,0.5f},{-0.25f,0.5f,0,0.5f},{0,0,0,1}};
		sState.materialTexCoord = 1; sState.textureEnabled = true;
		GXLoadTexMtxImm(matrix,GX_TEXMTX0,GX_MTX2x4);
		GXSetTexCoordGen2(GX_TEXCOORD0,GX_TG_MTX2X4,GX_TG_TEX1,GX_TEXMTX0,GX_FALSE,GX_PTIDENTITY);
		if (!hardwareUvTexGen()) continue;
		u64 decoded = 0;
		for (u32 frame = 0; frame < 2; ++frame) {
			meshCacheGpuIdle(); matrix[0][3] += 0.125f; matrix[1][0] -= 0.0625f;
			GXLoadTexMtxImm(matrix,GX_TEXMTX0,GX_MTX2x4);
			resetDraws(); referenceList(draw.list,draw.list+draw.bytes);
			std::vector<PspGxVertex> expected = triangles;
			resetDraws(); assert(drawMeshList(draw.list,draw.list+draw.bytes));
			assert(textureMappingMode == GU_TEXTURE_MATRIX && textureProjectionSource == GU_UV);
			assert(triangles.size() == expected.size());
			for (u32 i = 0; i < triangles.size(); ++i) equalVertex(triangles[i],expected[i]);
			if (!frame) decoded = sTimings.decodedVertices;
			else assert(sTransientUsed == 0 && sTimings.decodedVertices == decoded);
		}
		++tested;
	}
	clearMeshCache();
	printf("Retail map secondary UVs: %u real lists match CPU coordinates across animation; zero warm-frame vertex copies\n",tested);
}

void nativeModelNormalAnimation(const std::vector<ModelDraw>& draws)
{
	clearMeshCache();
	u32 native = 0, fallback = 0;
	for (const auto& draw : draws) {
		sState = draw.state; sState.raster = {};
		if (!sState.attributes[GX_VA_NRM].array) continue;
		sState.materialTexCoord = 0; sState.textureEnabled = true; sState.normalTextureByPosition = true;
		GXSetTexCoordGen2(GX_TEXCOORD0,GX_TG_MTX3X4,GX_TG_NRM,GX_TEXMTX0,GX_FALSE,GX_PTIDENTITY);
		u64 decoded = 0;
		bool nativeStream = false;
		for (u32 frame = 0; frame < 2; ++frame) {
			meshCacheGpuIdle();
			for (u32 slot = 0; slot < 10; ++slot) {
				Mtx matrix = {{0.5f,0.25f,0.125f,0.5f+slot*0.0625f+frame*0.125f},
				    {-0.25f,0.5f,-0.125f,0.5f-frame*0.0625f},{0,0,0,1}};
				GXLoadTexMtxImm(matrix,GX_TEXMTX0+slot*3,GX_MTX3x4);
			}
			resetDraws(); referenceList(draw.list,draw.list+draw.bytes);
			std::vector<PspGxVertex> expected = triangles;
			resetDraws(); assert(drawMeshList(draw.list,draw.list+draw.bytes));
			assert(triangles.size() == expected.size());
			for (u32 i = 0; i < triangles.size(); ++i) equalVertex(triangles[i],expected[i]);
			auto* entry = findCachedMesh(draw.list,draw.bytes); assert(entry);
			if (!frame) { decoded=sTimings.decodedVertices; nativeStream=entry->vertexSize==sizeof(PspGxNormalVertex); }
			else {
				assert(sTimings.decodedVertices == decoded);
				if (nativeStream) assert(sTransientUsed == 0 && textureProjectionSource == GU_NORMAL);
			}
		}
		if (nativeStream) ++native; else ++fallback;
	}
	clearMeshCache();
	printf("Retail reflection animation: %u native-normal lists with zero warm-frame copies, %u CPU fallbacks; all match CPU reference\n",native,fallback);
}

void modelTest(const char* path)
{
	std::ifstream file(path, std::ios::binary);
	assert(file.good());
	Reader r;
	r.data.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
	std::vector<std::array<f32, 3>> positions;
	std::vector<std::array<f32, 3>> normals;
	std::vector<std::array<f32, 2>> uv[8];
	std::vector<u32> colours;
	u32 oldDraws = 0, newDraws = 0;
	std::vector<ModelDraw> modelDraws;
	resetState();
	while (r.pos + 8 <= r.data.size()) {
		u32 chunk = r.read32(), length = r.read32(), next = r.pos + length;
		if (chunk == 0xffff) break;
		if (chunk == 0x10) {
			positions.resize(r.read32()); r.align();
			for (auto& p : positions) for (auto& v : p) v = r.readFloat();
			GXSetArray(GX_VA_POS, positions.data(), 12);
			GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
		} else if (chunk == 0x11) {
			normals.resize(r.read32()); r.align();
			for (auto& n : normals) for (auto& v : n) v = r.readFloat();
			GXSetArray(GX_VA_NRM, normals.data(), 12);
			GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_NRM, GX_NRM_XYZ, GX_F32, 0);
		} else if (chunk == 0x13) {
			colours.resize(r.read32()); r.align();
			memcpy(colours.data(), r.data.data() + r.pos, colours.size() * 4);
			GXSetArray(GX_VA_CLR0, colours.data(), 4);
			GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0);
		} else if (chunk >= 0x18 && chunk <= 0x1f) {
			auto& coords = uv[chunk - 0x18];
			coords.resize(r.read32()); r.align();
			for (auto& pair : coords) for (auto& v : pair) v = r.readFloat();
			GXAttr attr = (GXAttr)(GX_VA_TEX0 + chunk - 0x18);
			GXSetArray(attr, coords.data(), 8);
			GXSetVtxAttrFmt(GX_VTXFMT0, attr, GX_TEX_ST, GX_F32, 0);
		} else if (chunk == 0x30 && strstr(path, "/objects/pellets/")) {
			r.read32(); assert(r.read32() == 1); r.align();
			// Replay the authored TEV register values and stage recipes rather
			// than assuming an ordinary modulate material for pellet geometry.
			for (u32 reg = 0; reg < 3; ++reg) {
				GXColorS10 colour;
				colour.r = r.read16(); colour.g = r.read16(); colour.b = r.read16(); colour.a = r.read16();
				GXSetTevColorS10(GXTevRegID(GX_TEVREG0 + reg), colour);
				r.read32(); r.read32();
				u32 keys = r.read32(); r.pos += keys * 40;
				keys = r.read32(); r.pos += keys * 16;
			}
			for (u32 konst = 0; konst < 4; ++konst) {
				GXColor colour = {r.data[r.pos],r.data[r.pos+1],r.data[r.pos+2],r.data[r.pos+3]}; r.pos += 4;
				GXSetTevKColor(GXTevKColorID(konst), colour);
			}
			u32 stages = r.read32(); assert(stages == 4);
			for (u32 stage = 0; stage < stages; ++stage) {
				const u8* values = r.data.data()+r.pos; assert(r.pos+32 <= next); r.pos += 32;
				GXSetTevColorIn(GXTevStageID(stage),GXTevColorArg(values[8]),GXTevColorArg(values[9]),GXTevColorArg(values[10]),GXTevColorArg(values[11]));
				GXSetTevColorOp(GXTevStageID(stage),GXTevOp(values[12]),GXTevBias(values[13]),GXTevScale(values[14]),GXBool(values[15]),GXTevRegID(values[16]));
				GXSetTevAlphaIn(GXTevStageID(stage),GXTevAlphaArg(values[20]),GXTevAlphaArg(values[21]),GXTevAlphaArg(values[22]),GXTevAlphaArg(values[23]));
				GXSetTevAlphaOp(GXTevStageID(stage),GXTevOp(values[24]),GXTevBias(values[25]),GXTevScale(values[26]),GXBool(values[27]),GXTevRegID(values[28]));
				GXSetTevKAlphaSel(GXTevStageID(stage),GXTevKAlphaSel(values[5]));
			}
			GXSetNumTevStages(stages); assert(paletteMaterial());
			GXSetTexCoordGen2(GX_TEXCOORD0,GX_TG_MTX3X4,GX_TG_TEX0,GX_IDENTITY,GX_FALSE,GX_PTIDENTITY);
			sState.textureEnabled = true;
			assert(palettePrimaryColour() == GU_RGBA(0,51,255,200));
		} else if (chunk == 0x50) {
			u32 meshes = r.read32(); r.align();
			for (u32 m = 0; m < meshes; ++m) {
				r.read32();
				u32 flags = r.read32(), groups = r.read32();
				GXClearVtxDesc();
				GXSetVtxDesc(GX_VA_PNMTXIDX, flags & 1 ? GX_DIRECT : GX_NONE);
				GXSetVtxDesc(GX_VA_TEX1MTXIDX, flags & 2 ? GX_DIRECT : GX_NONE);
				GXSetVtxDesc(GX_VA_POS, GX_INDEX16);
				GXSetVtxDesc(GX_VA_NRM, GX_INDEX16);
				GXSetVtxDesc(GX_VA_CLR0, flags & 4 ? GX_INDEX16 : GX_NONE);
				for (u32 t = 0; t < 8; ++t) GXSetVtxDesc((GXAttr)(GX_VA_TEX0 + t), flags & (8 << t) ? GX_INDEX16 : GX_NONE);
				for (u32 g = 0; g < groups; ++g) {
					u32 deps = r.read32();
					for (u32 d = 0; d < deps; ++d) r.read16();
					u32 lists = r.read32();
					for (u32 l = 0; l < lists; ++l) {
						r.read32(); r.read32(); u32 size = r.read32(); r.align();
						oldDraws += compareList(r.data.data() + r.pos, size);
						ModelDraw draw = {r.data.data() + r.pos, size, sState, {}};
						draw.arrayBytes[GX_VA_POS] = positions.size() * sizeof(positions[0]);
						draw.arrayBytes[GX_VA_NRM] = normals.size() * sizeof(normals[0]);
						draw.arrayBytes[GX_VA_CLR0] = colours.size() * sizeof(colours[0]);
						for (u32 t = 0; t < 8; ++t) draw.arrayBytes[GX_VA_TEX0 + t] = uv[t].size() * sizeof(uv[t][0]);
						modelDraws.push_back(draw);
						if (!normals.empty()) {
							Mtx reflection = {{0.5f,0,0,0.5f},{0,0.5f,0,0.5f},{0,0,0,1}};
							GXLoadTexMtxImm(reflection, GX_TEXMTX0, GX_MTX2x4);
							GXSetTexCoordGen2(GX_TEXCOORD0, GX_TG_MTX3X4, GX_TG_NRM, GX_TEXMTX0, GX_FALSE, GX_PTIDENTITY);
							compareList(r.data.data() + r.pos, size);
							GXSetTexCoordGen2(GX_TEXCOORD0, GX_TG_MTX3X4, GX_TG_TEX0, GX_IDENTITY, GX_FALSE, GX_PTIDENTITY);
						}
						++newDraws; r.pos += size;
					}
				}
			}
		}
		r.pos = next;
	}
	printf("%s: identical triangles, GPU draws %u -> %u\n", path, oldDraws, newDraws);
	if (strstr(path,"/courses/")) nativeMapUvAnimation(modelDraws);
	nativeModelNormalAnimation(modelDraws);
	benchmarkModels(modelDraws);
	RecordedModel keep;
	keep.data = std::move(r.data); keep.positions = std::move(positions); keep.normals = std::move(normals);
	keep.colours = std::move(colours); keep.draws = std::move(modelDraws);
	for (u32 i = 0; i < 8; ++i) keep.uv[i] = std::move(uv[i]);
	recordedModels.push_back(std::move(keep));
}
} // namespace

extern "C" {
unsigned int sceKernelGetSystemTimeLow(void) { ++meshClockReads; return 0; }
void sceKernelDcacheWritebackRange(const void*, unsigned int) {}
void* sceGuGetMemory(int size) { u32 start = used; used += (size + 15) & ~15U; assert(used <= sizeof(memory)); return memory + start; }
int sceGuCheckList() { return used; }
int sceGuFinish() { if (recordingPresentation) presentationEvents.push_back(0); return 0; }
int sceGuSync(int, int) {
	if (recordingTransientReads) {
		for (const auto& read : queuedTransientReads) {
			assert(!memcmp(read.pixels,read.bytes.data(),read.bytes.size()));
			assert(static_cast<const u8*>(read.pixels)+read.bytes.size() <= sTransientVertices+sTransientPublished);
		}
		queuedTransientReads.clear();
	}
	if (recordingTextureReads) {
		for (const auto& read : queuedTextureReads) assert(!memcmp(read.pixels, read.bytes.data(), read.bytes.size()));
		queuedTextureReads.clear();
	}
	if (recordingPresentation) { presentationEvents.push_back(1); advanceScanout(gpuRefreshes); }
	return 0;
}
int sceGuStart(int, void*) {
	used = 0;
	if (recordingPresentation) {
		presentationEvents.push_back(4);
		assert(sdkRenderBuffer != visibleBuffer && (!pendingSwap || sdkRenderBuffer != pendingBuffer));
	}
	return 0;
}
unsigned int sceDisplayGetVcount() { return displayVcount; }
int sceDisplayWaitVblankStart() {
	++vblankWaits;
	if (recordingPresentation) presentationEvents.push_back(2);
	advanceScanout(1);
	return 0;
}
void guSwapBuffersCallback(GuSwapBuffersCallback callback) { swapCallback = callback; }
void* sceGuSwapBuffers() {
	assert(recordingPresentation && swapCallback);
	presentationEvents.push_back(3);
	swapCallback(&sdkDisplayBuffer, &sdkRenderBuffer);
	pendingBuffer = sdkDisplayBuffer; pendingSwap = true;
	return sdkRenderBuffer;
}
int sceGuDisplay(int) { return 0; }
void sceGuClearColor(unsigned int) {}
void sceGuClearDepth(unsigned int) {}
void sceGuClear(int) {
	if (recordingPresentation) {
		presentationEvents.push_back(5);
		assert(sState.drawBufferOffset == reinterpret_cast<uintptr_t>(sdkRenderBuffer));
		assert(sdkRenderBuffer != visibleBuffer && (!pendingSwap || sdkRenderBuffer != pendingBuffer));
	}
}
void sceGuEnable(int state) { guEnabled[state] = true; ++rasterCalls; }
void sceGuDisable(int state) { guEnabled[state] = false; ++rasterCalls; }
void sceGuDepthMask(int mask) { guDepthMask = mask; ++rasterCalls; }
void sceGuDepthFunc(int function) { guDepthFunction = function; ++rasterCalls; }
void sceGuFrontFace(int face) { guFrontFace = face; ++rasterCalls; }
void sceGuBlendFunc(int op, int source, int destination, unsigned int sourceFix, unsigned int destinationFix)
{
	guBlend[0] = op; guBlend[1] = source; guBlend[2] = destination;
	guBlend[3] = sourceFix; guBlend[4] = destinationFix; ++rasterCalls;
}
void sceGuAlphaFunc(int function, int reference, int mask)
{
	guAlpha[0] = function; guAlpha[1] = reference; guAlpha[2] = mask; ++rasterCalls;
}
void sceGuPixelMask(unsigned int mask) { guPixelMask = mask; ++rasterCalls; }
void sceGuScissor(int, int, int, int) {}
void sceGuTexMode(int mode, int, int, int swizzle) { movieFormat = mode; textureSwizzleMode = swizzle; }
void sceGuTexImage(int level, int width, int height, int stride, const void* pixels)
{
	assert(level == 0);
	if (movieFormat == GU_PSM_5650) assert(width == 512 && height == 512);
	else assert((movieFormat == GU_PSM_4444 || movieFormat == GU_PSM_DXT1) && width <= 512 && height <= 512);
	movieStride = stride; moviePixels = pixels;
}
void sceGuTexFunc(int function, int components) { textureFunction = function; textureComponents = components; }
void sceGuTexEnvColor(unsigned int colour) { textureEnvironment = colour; }
void sceGuTexFilter(int, int) {}
void sceGuTexWrap(int u, int v) { movieWrapU = u; movieWrapV = v; }
void sceGuTexScale(float, float) {}
void sceGuTexOffset(float, float) {}
void sceGuTexMapMode(int mode, unsigned int, unsigned int) { textureMappingMode = mode; }
void sceGuTexProjMapMode(int source) { textureProjectionSource = source; }
void sceGuTexFlush() {}
void sceGuFog(float, float, unsigned int) {}
void OSReport(const char*, ...) {}
void sceGuSetMatrix(int type, const ScePspFMatrix4* matrix) {
	if (type == GU_MODEL) { modelMatrix = *matrix; ++modelMatrixUploads; }
	if (type == GU_TEXTURE) textureGenerationMatrix = *matrix;
}
void sceGuBoneMatrix(unsigned int index, const ScePspFMatrix4* matrix) { assert(index < 8); bones[index] = *matrix; }
void sceGuDrawArray(int primitive, int format, int count, const void* indexData, const void* vertexData)
{
	++drawCalls;
	if (recordingTransientReads) {
		const u8* data = static_cast<const u8*>(vertexData);
		if (data >= sTransientVertices && data < sTransientVertices+sizeof(sTransientVertices)) {
			u32 maximum = count-1;
			if (indexData) { maximum=0; for (int i=0;i<count;++i) maximum=MAX(maximum,static_cast<const u16*>(indexData)[i]); }
			u32 bytes = (maximum+1)*((format & GU_WEIGHT_BITS) ? sizeof(PspGxSkinnedVertex)
			    : (format & GU_NORMAL_BITS) ? sizeof(PspGxNormalVertex) : sizeof(PspGxVertex));
			queuedTransientReads.push_back({data,std::vector<u8>(data,data+bytes)});
		}
	}
	if (recordMaterials) materialDraws.push_back({sState.materialPass,sState.raster,moviePixels,textureFunction,textureComponents});
	if (recordingTextureReads && sState.textureEnabled && sBoundTexture) {
		const auto* begin = reinterpret_cast<const u8*>(sBoundTexture->pixels);
		queuedTextureReads.push_back({begin, std::vector<u8>(begin, begin + sBoundTexture->byteCount)});
	}
	if (!recordGeometry) return;
	if (primitive == GU_SPRITES) {
		assert(format == (GU_TEXTURE_16BIT | GU_VERTEX_16BIT | GU_TRANSFORM_2D));
		assert(count == 2 && !indexData);
		const auto* pair = static_cast<const MovieVertex*>(vertexData);
		sprites.insert(sprites.end(), pair, pair + count);
		return;
	}
	std::vector<PspGxVertex> vertices;
	for (int i = 0; i < count; ++i) {
		u32 index = indexData ? static_cast<const u16*>(indexData)[i] : i;
		PspGxVertex v;
		f32 nx = 0, ny = 0, nz = 0;
		if (format & GU_WEIGHT_BITS) {
			assert((format & GU_WEIGHT_BITS) == GU_WEIGHT_8BIT);
			const auto& source = static_cast<const PspGxSkinnedVertex*>(vertexData)[index];
			v = source.vertex; v.x = v.y = v.z = 0;
			for (int b = 0; b < 8; ++b) if (source.weights[b]) {
				assert(source.weights[b] == 128);
				PspGxVertex part = source.vertex; transform(part, bones[b]);
				f32 weight = source.weights[b] * (1.0f / 128.0f);
				v.x += part.x * weight; v.y += part.y * weight; v.z += part.z * weight;
			}
		} else if (format & GU_NORMAL_BITS) {
			assert((format & GU_NORMAL_BITS) == GU_NORMAL_32BITF);
			const auto& source = static_cast<const PspGxNormalVertex*>(vertexData)[index];
			v = {source.u,source.v,source.colour,source.x,source.y,source.z};
			nx=source.nx; ny=source.ny; nz=source.nz;
		} else v = static_cast<const PspGxVertex*>(vertexData)[index];
		if (textureMappingMode == GU_TEXTURE_MATRIX && !(format & GU_TRANSFORM_2D)) {
			assert(textureProjectionSource == GU_POSITION || textureProjectionSource == GU_UV || textureProjectionSource == GU_NORMAL);
			// GE position texture generation precedes the model/view matrix.
			assert(textureProjectionSource != GU_POSITION || !(format & GU_WEIGHT_BITS));
			assert(textureProjectionSource != GU_NORMAL || ((format & GU_NORMAL_BITS) && !(format & GU_WEIGHT_BITS)));
			const f32* m = reinterpret_cast<const f32*>(&textureGenerationMatrix);
			f32 x = textureProjectionSource == GU_POSITION ? v.x : textureProjectionSource == GU_NORMAL ? nx : v.u;
			f32 y = textureProjectionSource == GU_POSITION ? v.y : textureProjectionSource == GU_NORMAL ? ny : v.v;
			f32 z = textureProjectionSource == GU_POSITION ? v.z : textureProjectionSource == GU_NORMAL ? nz : 0;
			v.u = m[0]*x + m[4]*y + m[8]*z + m[12];
			v.v = m[1]*x + m[5]*y + m[9]*z + m[13];
			f32 q = m[2]*x + m[6]*y + m[10]*z + m[14];
			assert(q == 1); v.u /= q; v.v /= q;
		}
		transform(v, modelMatrix);
		vertices.push_back(v);
	}
	if (primitive == GU_TRIANGLES) triangles.insert(triangles.end(), vertices.begin(), vertices.end());
	else {
		assert(primitive == GU_TRIANGLE_STRIP || primitive == GU_TRIANGLE_FAN);
		for (int i = 2; i < count; ++i) {
			if (primitive == GU_TRIANGLE_STRIP && indexData) {
				const auto* indices = static_cast<const u16*>(indexData);
				// Repeated native indices are the stitching triangles, which
				// rasterize no pixels. Preserve original geometric degenerates
				// whose distinct indices happen to have equal positions.
				if (indices[i-2] == indices[i-1] || indices[i-2] == indices[i] || indices[i-1] == indices[i]) continue;
			}
			triangles.push_back(vertices[primitive == GU_TRIANGLE_FAN ? 0 : i - 2 + (i & 1)]);
			triangles.push_back(vertices[primitive == GU_TRIANGLE_FAN ? i - 1 : i - 1 - (i & 1)]);
			triangles.push_back(vertices[i]);
		}
	}
}
}

extern "C" void sceGuSendCommandi(int command, int argument)
{
	static u32 base, vertexAddress, indexAddress;
	static int format;
	switch (command) {
	case 0x12: format = argument; break;
	case 0x10: base = (argument & 0xf0000) << 8; break;
	case 0x01: vertexAddress = base | (argument & 0xffffff); break;
	case 0x02: indexAddress = base | (argument & 0xffffff); break;
	case 0x04: {
		// Host pointers are wider than GE addresses. Resolve through the live
		// cache, verifying that both encoded addresses select the same entry.
		const void* vertices = nullptr;
		const u16* indices = nullptr;
		const u32 arena = reinterpret_cast<uintptr_t>(sTransientVertices) & 0xfffffff;
		const bool arenaVertex = vertexAddress >= arena && vertexAddress-arena < sTransientUsed;
		if (arenaVertex) vertices = sTransientVertices + vertexAddress-arena;
		const bool indexed = (format & GU_INDEX_BITS) != 0;
		if (indexed && indexAddress >= arena && indexAddress-arena < sTransientUsed)
			indices = reinterpret_cast<const u16*>(sTransientVertices + indexAddress-arena);
		u64 latestUse = 0;
		for (auto& set : sMeshCache) for (auto& entry : set) {
			if (!entry.storage) continue;
			auto* v = entry.storage + kMeshCacheDataOffset;
			auto* i = reinterpret_cast<u16*>(v + entry.vertexCount * entry.vertexSize);
			if ((arenaVertex || (reinterpret_cast<uintptr_t>(v) & 0xfffffff) == vertexAddress)
			    && indexed && (reinterpret_cast<uintptr_t>(i) & 0xfffffff) == indexAddress
			    && entry.lastUse > latestUse) {
				// ASan puts different allocation sizes in separate 64-bit address
				// regions whose low GE address bits can alias. The current lookup
				// has the newest use serial; PSP addresses have no such ambiguity.
				latestUse = entry.lastUse;
				assert(entry.gpuEpoch == sMeshCacheEpoch);
				if (!arenaVertex) vertices = v;
				indices = i;
			}
		}
		assert(vertices && (!indexed || indices));
		++deferredDrawCalls;
		sceGuDrawArray((argument >> 16) & 7, format, argument & 0xffff, indices, vertices);
		break;
	}
	default: assert(false);
	}
}

// Minimal pane/resource scaffolding lets the real P2DPicture code render
// through the GU recorder without loading the rest of the game's UI system.
P2DPane::P2DPane() : mPaneTree(this) { mWorldMtx.makeIdentity(); }
P2DPane::~P2DPane() {}
void P2DPane::drawSelf(int, int, const Matrix4f*) {}
P2DPane* P2DPane::search(u32, bool) { return nullptr; }
void P2DPane::makeMatrix(int, int) {}
void Matrix4f::makeIdentity() {
	memset(mMtx, 0, sizeof(mMtx));
	for (int i = 0; i < 4; ++i) mMtx[i][i] = 1;
}
void Matrix4f::multiplyTo(const Matrix4f& other, Matrix4f& result) const {
	for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) {
		result.mMtx[i][j] = 0;
		for (int k = 0; k < 4; ++k) result.mMtx[i][j] += mMtx[i][k] * other.mMtx[k][j];
	}
}
Texture::Texture() { mTexObj = nullptr; }
void Texture::attach() {}
void Texture::detach() {}
namespace zen { Texture* loadTexExp(const char*, bool, bool) { return nullptr; } }

void titleMenuPictureAlpha()
{
	struct ResidentTexture : Texture {
		void makeResident() override { ++pictureResidentCalls; }
	};
	struct MenuPicture : P2DPicture {
		MenuPicture(Texture* texture) : P2DPicture(texture) {}
		void render() {
			Matrix4f identity; identity.makeIdentity();
			drawTexCoord(0, 0, 640, 480, 0, 0, 1, 0, 0, 1, 1, 1, &identity);
		}
	};
	resetState(); resetDraws();
	ResidentTexture texture;
	texture.mWidth = texture.mHeight = 8;
	u8 pixels[64]; memset(pixels, 255, sizeof(pixels));
	// The private layout contains a native pointer and grows on a 64-bit host.
	// Allocate that layout while exercising the public GX API.
	GXTexObjPriv object = {};
	texture.mTexObj = reinterpret_cast<GXTexObj*>(&object);
	GXInitTexObj(texture.mTexObj, pixels, 8, 8, GX_TF_I8, GX_CLAMP, GX_CLAMP, GX_FALSE);
	// GX's image address is 32 bits. Warm conversion with the valid host
	// pointer, then use its encoded address for the actual picture cache hit.
	PspGxTexture* converted = convertTexture(pixels, 8, 8, GX_TF_I8);
	assert(converted);
	converted->source = reinterpret_cast<void*>(uintptr_t(object.image3));
	MenuPicture background(&texture);
	background.setAlpha(0); // Same setup as ogScrTitleMgr's 'back' panes.
	pictureResidentCalls = 0;
	background.render();
	assert(pictureResidentCalls == 0 && drawCalls == 0 && triangles.empty());
	// Exercise the actual P2D TEV configuration and FIFO path at every alpha.
	for (u32 alpha = 1; alpha <= 255; ++alpha) {
		resetDraws(); background.setAlpha(alpha); background.render();
		assert(drawCalls == 1 && triangles.size() == 6);
		assert(guEnabled[GU_BLEND]);
		for (const auto& vertex : triangles) assert(vertex.colour == GU_RGBA(255,255,255,alpha));
		assert(triangles[0].x == 0 && triangles[0].y == 0);
		assert(triangles[2].x == 640 && triangles[2].y == 480);
		assert(triangles[2].u == 1 && triangles[2].v == 1);
	}
	assert(pictureResidentCalls == 255);
	resetDraws(); background.setAlpha(0); background.render();
	assert(pictureResidentCalls == 255 && drawCalls == 0);
	releaseTexture(*converted);
	puts("Title menu picture transparency, all fade levels and opaque restoration checks passed");
}

void pelletPaletteMaterial()
{
	clearMeshCache(); resetState(); resetDraws();
	// Exact stage recipes extracted from all four numbered pellet models.
	GXSetNumTevStages(4);
	GXSetTevColorIn(GX_TEVSTAGE0, GX_CC_C0, GX_CC_ZERO, GX_CC_TEXC, GX_CC_TEXC);
	GXSetTevColorIn(GX_TEVSTAGE1, GX_CC_CPREV, GX_CC_TEXC, GX_CC_TEXA, GX_CC_ZERO);
	GXSetTevColorIn(GX_TEVSTAGE2, GX_CC_ZERO, GX_CC_RASC, GX_CC_CPREV, GX_CC_TEXC);
	GXSetTevColorIn(GX_TEVSTAGE3, GX_CC_ZERO, GX_CC_RASC, GX_CC_CPREV, GX_CC_ZERO);
	for (GXTevStageID stage : {GX_TEVSTAGE0,GX_TEVSTAGE1,GX_TEVSTAGE2})
		GXSetTevAlphaIn(stage, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO);
	GXSetTevAlphaIn(GX_TEVSTAGE3, GX_CA_ZERO, GX_CA_A0, GX_CA_KONST, GX_CA_ZERO);
	GXSetTevAlphaOp(GX_TEVSTAGE3, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_FALSE, GX_TEVPREV);
	GXSetTevColorOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GXSetTevKColor(GX_KCOLOR0, (GXColor){255,255,255,255});
	GXSetTevKAlphaSel(GX_TEVSTAGE3, GX_TEV_KASEL_K0_A);
	GXSetChanMatColor(GX_COLOR0A0, (GXColor){255,255,255,19}); // Lighting alpha must not replace A0.
	sState.textureEnabled = true;
	f32 positions[][3] = {{0,0,0},{1,0,0},{1,1,0},{0,1,0}};
	GXSetVtxDesc(GX_VA_POS, GX_INDEX8);
	GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
	GXSetArray(GX_VA_POS, positions, 12);
	u8 list[] = {GX_QUADS,0,4,0,1,2,3};
	const GXColorS10 colours[] = {{255,51,0,200},{255,220,0,200},{0,51,255,200}};
	u64 decoded = sTimings.decodedVertices;
	for (u32 frame = 0; frame < 12; ++frame) for (const auto& colour : colours) {
		meshCacheGpuIdle(); GXSetTevColorS10(GX_TEVREG0, colour);
		compareList(list, sizeof(list));
		assert(textureFunction == GU_TFX_BLEND && textureComponents == GU_TCC_RGB && textureEnvironment == 0x00ffffff);
		for (const auto& vertex : triangles) assert(vertex.colour == GU_RGBA(colour.r,colour.g,colour.b,200));
		// Native blend semantics: the full intensity ramp changes RGB, while
		// even fully black/transparent mask texels retain register opacity.
		for (u32 intensity = 0; intensity < 256; ++intensity) {
			u32 mask = GU_RGBA(intensity,intensity,intensity,intensity);
			u32 primary = triangles[0].colour;
			u32 alpha = textureComponents == GU_TCC_RGB ? primary >> 24 : (primary>>24) * (mask>>24) / 255;
			assert(alpha == 200);
			const s16 channels[] = {colour.r,colour.g,colour.b};
			for (u32 c = 0; c < 3; ++c) {
				u32 value = ((primary>>(c*8))&255) * (255-((mask>>(c*8))&255));
				value += ((textureEnvironment>>(c*8))&255) * ((mask>>(c*8))&255);
				assert(value/255 == u32(channels[c]) + (255-channels[c])*intensity/255);
			}
		}
	}
	assert(sTimings.decodedVertices == decoded + 12); // Three cached color variants, no repeated conversion.
	GXSetTevKColor(GX_KCOLOR0, (GXColor){255,255,255,128});
	compareList(list, sizeof(list));
	for (const auto& vertex : triangles) assert(vertex.colour >> 24 == 200*128/255);
	GXSetTevKAlphaSel(GX_TEVSTAGE3, GX_TEV_KASEL_1_2);
	compareList(list, sizeof(list));
	for (const auto& vertex : triangles) assert(vertex.colour >> 24 == 200*128/255);
	GXSetTevAlphaOp(GX_TEVSTAGE3, GX_TEV_SUB, GX_TB_ZERO, GX_CS_SCALE_1, GX_FALSE, GX_TEVPREV);
	assert(!paletteMaterial()); // A different final alpha equation cannot use this approximation.
	GXSetTevAlphaOp(GX_TEVSTAGE3, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_FALSE, GX_TEVPREV);
	GXSetNumTevStages(3); assert(!paletteMaterial());
	GXSetNumTevStages(4); assert(paletteMaterial());
	// Switching to ordinary particles/HUD must restore texture alpha.
	GXSetTevOp(GX_TEVSTAGE0, GX_MODULATE); GXSetNumTevStages(1);
	compareList(list, sizeof(list));
	assert(!paletteMaterial() && textureFunction == GU_TFX_MODULATE && textureComponents == GU_TCC_RGBA);
	clearMeshCache();
	puts("Pellet palettes: red/yellow/blue RGB ramps retain register alpha; cached colors, konst alpha and particle/HUD restoration passed");
}

void nativeMaterialPasses()
{
	clearMeshCache(); resetState(); resetDraws();
	meshCacheGpuIdle(); for (auto& texture : sTextureCache) releaseTexture(texture);
	GXTexObjPriv objects[3] = {};
	u8 pixels[3][64];
	for (u32 i = 0; i < 3; ++i) {
		memset(pixels[i], 85+i*68, 64);
		GXInitTexObj(reinterpret_cast<GXTexObj*>(&objects[i]),pixels[i],8,8,GX_TF_I8,GX_CLAMP,GX_CLAMP,GX_FALSE);
		auto* converted = convertTexture(pixels[i],8,8,GX_TF_I8); assert(converted);
		converted->source = reinterpret_cast<void*>(uintptr_t(objects[i].image3));
		GXLoadTexObj(reinterpret_cast<GXTexObj*>(&objects[i]),GXTexMapID(i));
	}
	GXSetNumTexGens(3); GXSetNumTevStages(3);
	GXSetTevOp(GX_TEVSTAGE0,GX_MODULATE);
	GXSetTevOrder(GX_TEVSTAGE0,GX_TEXCOORD0,GX_TEXMAP0,GX_COLOR0A0);
	GXSetTevOp(GX_TEVSTAGE1,GX_DECAL);
	GXSetTevOrder(GX_TEVSTAGE1,GX_TEXCOORD1,GX_TEXMAP1,GX_COLOR0A0);
	GXSetTevColorIn(GX_TEVSTAGE2,GX_CC_ZERO,GX_CC_ONE,GX_CC_CPREV,GX_CC_TEXC);
	GXSetTevColorOp(GX_TEVSTAGE2,GX_TEV_ADD,GX_TB_ZERO,GX_CS_SCALE_1,GX_TRUE,GX_TEVPREV);
	GXSetTevOrder(GX_TEVSTAGE2,GX_TEXCOORD2,GX_TEXMAP2,GX_COLOR0A0);
	GXSetTexCoordGen2(GX_TEXCOORD0,GX_TG_MTX2X4,GX_TG_TEX0,GX_TEXMTX0,GX_FALSE,GX_PTIDENTITY);
	GXSetTexCoordGen2(GX_TEXCOORD1,GX_TG_MTX2X4,GX_TG_TEX1,GX_TEXMTX1,GX_FALSE,GX_PTIDENTITY);
	GXSetTexCoordGen2(GX_TEXCOORD2,GX_TG_MTX2X4,GX_TG_NRM,GX_TEXMTX2,GX_FALSE,GX_PTIDENTITY);
	Mtx uvMatrix = {{2,0,0,0.1f},{0,3,0,0.2f},{0,0,0,1}};
	Mtx secondMatrix = {{0.5f,0,0,0.25f},{0,0.5f,0,0.1f},{0,0,0,1}};
	Mtx normalMatrix = {{0.5f,0,0,0.5f},{0,0.5f,0,0.5f},{0,0,0,1}};
	GXLoadTexMtxImm(uvMatrix,GX_TEXMTX0,GX_MTX2x4);
	GXLoadTexMtxImm(secondMatrix,GX_TEXMTX1,GX_MTX2x4);
	GXLoadTexMtxImm(normalMatrix,GX_TEXMTX2,GX_MTX2x4);
	f32 positions[][3] = {{0,0,0},{1,0,0},{0,1,0}};
	f32 normals[][3] = {{0,0,1},{1,0,0},{0,1,0}};
	f32 uv0[][2] = {{0,0},{1,0},{0,1}}, uv1[][2] = {{0.4f,0.2f},{0.8f,0.2f},{0.4f,0.6f}};
	GXSetVtxDesc(GX_VA_TEX1MTXIDX,GX_DIRECT);
	for (GXAttr attr : {GX_VA_POS,GX_VA_NRM,GX_VA_TEX0,GX_VA_TEX1}) GXSetVtxDesc(attr,GX_INDEX8);
	GXSetVtxAttrFmt(GX_VTXFMT0,GX_VA_POS,GX_POS_XYZ,GX_F32,0);
	GXSetVtxAttrFmt(GX_VTXFMT0,GX_VA_NRM,GX_NRM_XYZ,GX_F32,0);
	GXSetVtxAttrFmt(GX_VTXFMT0,GX_VA_TEX0,GX_TEX_ST,GX_F32,0);
	GXSetVtxAttrFmt(GX_VTXFMT0,GX_VA_TEX1,GX_TEX_ST,GX_F32,0);
	GXSetArray(GX_VA_POS,positions,12); GXSetArray(GX_VA_NRM,normals,12);
	GXSetArray(GX_VA_TEX0,uv0,8); GXSetArray(GX_VA_TEX1,uv1,8);
	u8 list[] = {GX_TRIANGLES,0,3, GX_TEXMTX1,0,0,0,0, GX_TEXMTX1,1,1,1,1, GX_TEXMTX1,2,2,2,2};
	GXSetChanMatColor(GX_COLOR0A0,(GXColor){200,100,50,255});
	GXSetZMode(GX_TRUE,GX_LEQUAL,GX_TRUE);
	GXSetBlendMode(GX_BM_NONE,GX_BL_ONE,GX_BL_ZERO,GX_LO_COPY);
	GXSetAlphaCompare(GX_GEQUAL,128,GX_AOP_AND,GX_LEQUAL,255);
	GXSetFog(GX_FOG_LINEAR,0,100,1,1000,(GXColor){1,2,3,255});
	GXSetColorUpdate(GX_TRUE);
	auto* originalTexture = sBoundTexture;
	recordMaterials = true; recordingTextureReads = true;
	u64 decoded = sTimings.decodedVertices;
	GXCallDisplayList(list,sizeof(list));
	assert(drawCalls == 3 && triangles.size() == 9 && materialDraws.size() == 3);
	assert(sTimings.decodedVertices == decoded+9);
	assert(materialDraws[0].pixels == originalTexture->pixels);
	assert(materialDraws[0].pass == 0 && materialDraws[1].pass == MaterialAlpha && materialDraws[2].pass == MaterialAdd);
	assert(materialDraws[1].components == GU_TCC_RGBA && materialDraws[2].components == GU_TCC_RGB);
	for (u32 i = 0; i < 3; ++i) {
		assert(triangles[i].u == uv0[i][0]*2+0.1f && triangles[i].v == uv0[i][1]*3+0.2f);
		assert(triangles[3+i].u == uv1[i][0]*0.5f+0.25f && triangles[3+i].v == uv1[i][1]*0.5f+0.1f);
		assert(triangles[6+i].u == normals[i][0]*0.5f+0.5f && triangles[6+i].v == normals[i][1]*0.5f+0.5f);
		for (u32 pass : {3U,6U}) {
			assert(triangles[i].x == triangles[pass+i].x && triangles[i].y == triangles[pass+i].y && triangles[i].z == triangles[pass+i].z);
		}
	}
	for (u32 pass : {1U,2U}) {
		const auto& raster = materialDraws[pass].raster;
		assert(raster.depthMask[0] == GU_TRUE && raster.depthFunction[0] == GU_EQUAL);
		assert(!(raster.enables & ((1U<<GU_FOG)|(1U<<GU_ALPHA_TEST))));
		assert(raster.pixelMask[0] == 0xff000000);
	}
	assert(sBoundTexture == originalTexture && sState.materialPass == 0 && sState.materialTexCoord == 0);
	assert(sState.texSource == GX_TG_TEX0 && sState.texMatrix == GX_TEXMTX0);
	assert(guDepthMask == GU_FALSE && guDepthFunction == guDepthCompare(GX_LEQUAL));
	assert(!guEnabled[GU_BLEND] && guEnabled[GU_FOG] && guEnabled[GU_ALPHA_TEST] && guPixelMask == 0);
	assert(textureFunction == GU_TFX_MODULATE && textureComponents == GU_TCC_RGBA);
	// All three cached streams retain geometry; only animated UVs refresh.
	decoded = sTimings.decodedVertices;
	for (u32 frame = 0; frame < 8; ++frame) {
		resetDraws(); secondMatrix[0][3] += 0.03125f;
		GXLoadTexMtxImm(secondMatrix,GX_TEXMTX1,GX_MTX2x4);
		GXCallDisplayList(list,sizeof(list));
		assert(drawCalls == 3 && triangles[3].u == uv1[0][0]*0.5f+secondMatrix[0][3]);
		assert(sTimings.decodedVertices == decoded);
	}
	sceGuSync(GU_SYNC_FINISH,GU_SYNC_WHAT_DONE); recordingTextureReads = false;
	// Transparent geometry must retain its comparison and disable depth writes.
	GXSetZMode(GX_TRUE,GX_LEQUAL,GX_FALSE);
	GXSetChanMatColor(GX_COLOR0A0,(GXColor){200,100,50,128});
	resetDraws(); GXCallDisplayList(list,sizeof(list));
	assert(materialDraws[1].raster.depthFunction[0] == u32(guDepthCompare(GX_LEQUAL)));
	assert(triangles[3].colour >> 24 == 128 && triangles[6].colour >> 24 == 128);
	// Unsupported operators and output registers cannot trigger extra draws.
	GXSetTevColorOp(GX_TEVSTAGE1,GX_TEV_SUB,GX_TB_ZERO,GX_CS_SCALE_1,GX_TRUE,GX_TEVPREV);
	GXSetTevColorOp(GX_TEVSTAGE2,GX_TEV_ADD,GX_TB_ZERO,GX_CS_SCALE_1,GX_TRUE,GX_TEVREG1);
	resetDraws(); GXCallDisplayList(list,sizeof(list)); assert(drawCalls == 1);
	GXSetTevOp(GX_TEVSTAGE1,GX_BLEND);
	GXSetNumTevStages(2); assert(secondaryTexturePass(sState.stages[1]) == MaterialWhiten);
	resetDraws(); GXCallDisplayList(list,sizeof(list)); assert(drawCalls == 2);
	GXSetTevColorIn(GX_TEVSTAGE1,GX_CC_ZERO,GX_CC_TEXC,GX_CC_CPREV,GX_CC_ZERO);
	GXSetChanMatColor(GX_COLOR0A0,(GXColor){200,100,50,255});
	resetDraws(); GXCallDisplayList(list,sizeof(list));
	assert(drawCalls == 2 && materialDraws[1].pass == MaterialMultiply);
	assert(materialDraws[1].raster.blend[1] == GU_DST_COLOR && materialDraws[1].raster.blend[2] == GU_FIX);
	assert(materialDraws[1].raster.blend[4] == 0 && materialDraws[1].components == GU_TCC_RGB);
	GXSetChanMatColor(GX_COLOR0A0,(GXColor){200,100,50,128});
	resetDraws(); GXCallDisplayList(list,sizeof(list)); assert(drawCalls == 1);
	GXSetTevOp(GX_TEVSTAGE1,GX_DECAL);
	GXSetTevOrder(GX_TEVSTAGE1,GX_TEXCOORD1,GXTexMapID(GX_TEX_DISABLE|GX_TEXMAP1),GX_COLOR0A0);
	resetDraws(); GXCallDisplayList(list,sizeof(list)); assert(drawCalls == 1);
	GXSetTevOrder(GX_TEVSTAGE1,GX_TEXCOORD1,GX_TEXMAP1,GX_COLOR0A0);
	GXTexObjPriv bad = {};
	GXInitTexObj(reinterpret_cast<GXTexObj*>(&bad),nullptr,8,8,GX_TF_I8,GX_CLAMP,GX_CLAMP,GX_FALSE);
	GXLoadTexObj(reinterpret_cast<GXTexObj*>(&bad),GX_TEXMAP1);
	resetDraws(); GXCallDisplayList(list,sizeof(list));
	assert(drawCalls == 1 && sBoundTexture == originalTexture && sState.textureEnabled && !sState.textureLoadFailed);
	GXLoadTexObj(reinterpret_cast<GXTexObj*>(&objects[1]),GX_TEXMAP1);
	resetDraws(); GXCallDisplayList(list,sizeof(list)); assert(drawCalls == 2);
	GXSetNumTevStages(1); resetDraws(); GXCallDisplayList(list,sizeof(list)); assert(drawCalls == 1);
	recordMaterials = false; clearMeshCache();
	meshCacheGpuIdle(); for (auto& texture : sTextureCache) releaseTexture(texture);
	puts("Native material passes: independent UV/matrix/normal streams, alpha/add/whiten blends, cached animation, queued texture lifetime and render-state restoration passed");
}

void cachedTransientSubmission()
{
	for (u32 sample = 0; sample < 1024; ++sample) {
		Mtx matrix;
		for (u32 row=0;row<3;++row) for (u32 column=0;column<4;++column) matrix[row][column] = (s32(sample*37+row*13+column*7)-15000)/17.0f;
		u32 commands[13]; modelMatrixCommands(matrix,commands);
		const auto sdkMatrix = positionMatrix(matrix);
		const f32* packed = reinterpret_cast<const f32*>(&sdkMatrix);
		assert(commands[0] == 0x3a000000);
		for (u32 column=0;column<4;++column) for (u32 row=0;row<3;++row) {
			u32 bits; memcpy(&bits,packed+column*4+row,4);
			assert(commands[1+column*3+row] == (0x3b000000 | (bits>>8)));
		}
	}
	clearMeshCache(); resetState(); resetDraws(); sState.listOpen = true;
	recordingTransientReads = true;
	u64 kicks = sTimings.transientKicks, deferred = sTimings.transientDeferredDraws;
	for (u32 draw = 0; draw < 33; ++draw) {
		GXBegin(GX_QUADS,GX_VTXFMT0,4);
		for (u32 i = 0; i < 4; ++i) { GXPosition3f32(draw,i,0); GXTexCoord2f32(i&1,i>>1); }
		GXEnd();
	}
	assert(drawCalls == 33 && deferredDrawCalls == 30 && queuedTransientReads.size() == 33);
	assert(sTimings.transientKicks-kicks == 3 && sTimings.transientDeferredDraws-deferred == 30);
	assert(used == 0); // No transient SDK allocation/stall updates.
	assert(sTransientPublished == sTransientUsed && sTransientUsed == 33*256);
	// Finish must publish a partial batch before the GE consumes its vertices.
	GXBegin(GX_TRIANGLES,GX_VTXFMT0,3);
	for (u32 i=0;i<3;++i) GXPosition3f32(10,i,0);
	GXEnd(); assert(sTransientPublished < sTransientUsed);
	finishGuList(); sceGuSync(GU_SYNC_FINISH,GU_SYNC_WHAT_DONE);
	assert(queuedTransientReads.empty() && sTransientPublished == sTransientUsed);
	// All arena bytes remain alive until an exhaustion sync; only then may
	// allocation wrap and overwrite the first frame's geometry.
	u32 paddingBytes = sizeof(sTransientVertices)-sTransientUsed;
	void* padding = allocateTransientVertices(paddingBytes); assert(padding);
	memset(padding,0xa5,paddingBytes);
	u64 splits = sTimings.transientArenaSplits, epoch = sMeshCacheEpoch;
	void* next = allocateTransientVertices(64);
	assert(next == sTransientVertices && sTransientUsed == 64 && sTransientPublished == 0);
	assert(sTimings.transientArenaSplits == splits+1 && sMeshCacheEpoch == epoch+1);
	recordingTransientReads = false; sState.listOpen = false;
	meshCacheGpuIdle();
	puts("Cached transient arena: 33 quads use 3 draw publications and zero SDK allocations; partial batches, cache-line ownership and synchronized arena wrap passed");
}

void nativeSpecularPass()
{
	clearMeshCache(); resetState(); resetDraws();
	memset(sSpecularLookups,0,sizeof(sSpecularLookups));
	f32 positions[][3] = {{0,0,0},{1,0,0},{0,1,0}};
	f32 normals[][3] = {{0,0,1},{1,0,0},{0,1,0}};
	GXSetVtxDesc(GX_VA_PNMTXIDX,GX_DIRECT);
	GXSetVtxDesc(GX_VA_POS,GX_INDEX8); GXSetVtxDesc(GX_VA_NRM,GX_INDEX8);
	GXSetVtxAttrFmt(GX_VTXFMT0,GX_VA_POS,GX_POS_XYZ,GX_F32,0);
	GXSetVtxAttrFmt(GX_VTXFMT0,GX_VA_NRM,GX_NRM_XYZ,GX_F32,0);
	GXSetArray(GX_VA_POS,positions,12); GXSetArray(GX_VA_NRM,normals,12);
	u8 list[] = {GX_TRIANGLES,0,3, 0,0,0, 3,1,1, 0,2,2};
	Mtx identity = {{1,0,0,0},{0,1,0,0},{0,0,1,0}};
	GXLoadNrmMtxImm(identity,GX_PNMTX0); GXLoadNrmMtxImm(identity,GX_PNMTX1);
	GXSetNumTexGens(0); GXSetNumTevStages(2);
	GXSetTevColorIn(GX_TEVSTAGE0,GX_CC_ZERO,GX_CC_C0,GX_CC_RASC,GX_CC_ZERO);
	GXSetTevColorOp(GX_TEVSTAGE0,GX_TEV_ADD,GX_TB_ZERO,GX_CS_SCALE_1,GX_TRUE,GX_TEVPREV);
	GXSetTevColorS10(GX_TEVREG0,(GXColorS10){50,100,200,255});
	GXSetTevColorIn(GX_TEVSTAGE1,GX_CC_ZERO,GX_CC_CPREV,GX_CC_ONE,GX_CC_RASC);
	GXSetTevColorOp(GX_TEVSTAGE1,GX_TEV_ADD,GX_TB_ZERO,GX_CS_SCALE_1,GX_TRUE,GX_TEVPREV);
	GXSetTevOrder(GX_TEVSTAGE1,GX_TEXCOORD_NULL,GX_TEXMAP_NULL,GX_COLOR1A1);
	GXSetChanCtrl(GX_COLOR1,GX_TRUE,GX_SRC_REG,GX_SRC_REG,GX_LIGHT7,GX_DF_NONE,GX_AF_SPEC);
	GXSetChanMatColor(GX_COLOR1A1,(GXColor){128,255,255,255});
	GXSetChanMatColor(GX_COLOR0A0,(GXColor){255,255,255,255});
	GXLightObj light = {};
	GXInitSpecularDir(&light,0,0,-1);
	GXInitLightAttn(&light,0,0,1,0.25f,0,0.75f);
	GXInitLightColor(&light,(GXColor){200,100,50,255}); GXLoadLightObjImm(&light,GX_LIGHT7);
	GXSetZMode(GX_TRUE,GX_LEQUAL,GX_TRUE); GXSetBlendMode(GX_BM_NONE,GX_BL_ONE,GX_BL_ZERO,GX_LO_COPY);
	GXSetAlphaCompare(GX_ALWAYS,0,GX_AOP_AND,GX_ALWAYS,0); GXSetFog(GX_FOG_NONE,0,0,0,0,(GXColor){}); GXSetColorUpdate(GX_TRUE);
	recordMaterials = true;
	GXCallDisplayList(list,sizeof(list));
	assert(drawCalls == 2 && triangles.size() == 6);
	assert(triangles[0].colour == GU_RGBA(50,100,200,255));
	assert(triangles[3].colour == GU_RGBA(200*128/255,100,50,255));
	assert(triangles[3].u == 1 && triangles[4].u == 0.5f && triangles[5].u == 0.5f);
	assert(!sState.textureEnabled && !sState.normalTextureByPosition && !guEnabled[GU_TEXTURE_2D]);
	const auto* lookup = static_cast<const u16*>(materialDraws[1].pixels);
	assert(lookup[texturePixelOffset(0,0,256,8)] == 0xf000);
	assert((lookup[texturePixelOffset(255,0,256,8)] & 0xfff) == 0xfff);
	std::vector<u16> queued(lookup,lookup+256*8);
	u64 decoded = sTimings.decodedVertices;
	identity[0][0] = 0; identity[0][2] = 1; identity[2][0] = -1; identity[2][2] = 0;
	GXLoadNrmMtxImm(identity,GX_PNMTX0);
	resetDraws(); GXCallDisplayList(list,sizeof(list));
	assert(drawCalls == 2 && sTimings.decodedVertices == decoded && triangles[3].u == 0.5f && triangles[5].u == 0.5f);
	assert(!memcmp(lookup,queued.data(),sizeof(u16)*256*8));
	GXSetChanCtrl(GX_COLOR1A1,GX_FALSE,GX_SRC_REG,GX_SRC_REG,0,GX_DF_NONE,GX_AF_NONE);
	resetDraws(); GXCallDisplayList(list,sizeof(list)); assert(drawCalls == 1);
	// Curve changes use new buffers while previous draws remain queued.
	for (u32 i = 1; i < 8; ++i) { sState.specularLight.k[0] = i; assert(bindSpecularLookup()); }
	sState.specularLight.k[0] = 20; assert(!bindSpecularLookup());
	assert(!memcmp(lookup,queued.data(),sizeof(u16)*256*8));
	meshCacheGpuIdle(); assert(bindSpecularLookup());
	recordMaterials = false; clearMeshCache();
	puts("Native specular: authored channel-1 addition, normal/bone animation, tint/opacity, cached UV refresh and pinned attenuation curves passed");
}

void pelletTextureLayers(const char* path)
{
	// Replay retail sampler bindings too: their order differs from the image
	// chunk (sphere, number decal, then normal-generated reflection).
	Reader r; std::ifstream file(path,std::ios::binary); assert(file.good());
	r.data.assign(std::istreambuf_iterator<char>(file),std::istreambuf_iterator<char>());
	struct Image { const u8* data; u16 width,height; GXTexFmt format; };
	std::vector<Image> images;
	std::vector<u16> attributes;
	std::vector<MaterialStage> stages;
	std::vector<MaterialTexGen> gens;
	std::vector<u32> bindings;
	const GXTexFmt formats[] = {GX_TF_RGB565,GX_TF_CMPR,GX_TF_RGB5A3,GX_TF_I4,GX_TF_I8,GX_TF_IA4,GX_TF_IA8,GX_TF_RGBA8};
	while (r.pos+8 <= r.data.size()) {
		u32 chunk = r.read32(), bytes = r.read32(), next = r.pos+bytes;
		if (chunk == 0xffff) break;
		if (chunk == 0x20) {
			u32 count = r.read32(); r.align();
			for (u32 i = 0; i < count; ++i) {
				u16 width = r.read16(),height = r.read16(); u32 format = r.read32();
				for (u32 j = 0; j < 5; ++j) r.read32();
				u32 size = r.read32(); assert(format < ARRAY_SIZE(formats) && r.pos+size <= next);
				images.push_back({r.data.data()+r.pos,width,height,formats[format]}); r.pos += size;
			}
		} else if (chunk == 0x22) {
			u32 count = r.read32(); r.align();
			for (u32 i = 0; i < count; ++i) { attributes.push_back(r.read16()); r.pos += 10; }
		} else if (chunk == 0x30) {
			r.read32(); assert(r.read32() == 1); r.align();
			for (u32 reg = 0; reg < 3; ++reg) {
				r.pos += 16; u32 keys = r.read32(); r.pos += keys*40; keys = r.read32(); r.pos += keys*16;
			}
			r.pos += 16; u32 count = r.read32(); assert(count == 4);
			for (u32 i = 0; i < count; ++i) {
				const u8* v = r.data.data()+r.pos; r.pos += 32;
				MaterialStage stage = {};
				memcpy(stage.colour,v+8,4); stage.op=v[12]; stage.bias=v[13]; stage.scale=v[14]; stage.output=v[16];
				stage.texCoord=v[0]; stage.texMap=v[1]; stage.channel=v[2]; stage.ordered=true; stages.push_back(stage);
			}
			assert(r.read32() & 1); r.pos += 12; // PVW flag, texture index, RGBA, TEV index.
			r.pos += 12; u32 keys = r.read32(); r.pos += keys*40; keys = r.read32(); r.pos += keys*16;
			r.pos += 24; // Lighting and PE state.
			r.pos += 16; count = r.read32(); u32 matrix = GX_TEXMTX0;
			for (u32 i = 0; i < count; ++i) {
				const u8* v = r.data.data()+r.pos; r.pos += 4;
				assert(v[0] == i); gens.push_back({GXTexGenType(v[1]),GXTexGenSrc(v[2]),v[3] == 10 ? u32(GX_IDENTITY) : matrix});
				matrix += 3;
			}
			count = r.read32();
			for (u32 i = 0; i < count; ++i) {
				bindings.push_back(r.read32()); r.pos += 48;
				for (u32 anim = 0; anim < 3; ++anim) { keys = r.read32(); r.pos += keys*40; }
			}
		}
		r.pos = next;
	}
	assert(images.size() == 3 && bindings.size() == 3 && gens.size() == 3 && stages.size() == 4);
	assert(attributes[bindings[0]] == 1 && attributes[bindings[1]] == 2 && attributes[bindings[2]] == 0);
	const auto& draws = recordedModels.back().draws;
	clearMeshCache(); meshCacheGpuIdle(); for (auto& texture : sTextureCache) releaseTexture(texture);
	MaterialTexture samplers[3];
	for (u32 i = 0; i < 3; ++i) {
		const auto& image = images[attributes[bindings[i]]];
		GXTexObjPriv object = {};
		GXInitTexObj(reinterpret_cast<GXTexObj*>(&object),const_cast<u8*>(image.data),image.width,image.height,image.format,GX_REPEAT,GX_REPEAT,GX_FALSE);
		GXInitTexObjLOD(reinterpret_cast<GXTexObj*>(&object),GX_LINEAR,GX_LINEAR,0,0,0,GX_FALSE,GX_FALSE,GX_ANISO_1);
		auto* converted = convertTexture(image.data,image.width,image.height,image.format); assert(converted);
		converted->source = reinterpret_cast<void*>(uintptr_t(object.image3));
		samplers[i] = {object,true};
	}
	u64 decoded = 0, misses = sTimings.textureMisses;
	const GXColorS10 colours[] = {{255,51,0,200},{255,220,0,200},{0,51,255,200}};
	recordMaterials = true; recordingTextureReads = true;
	for (u32 frame = 0; frame < 4; ++frame) {
		meshCacheGpuIdle();
		for (const auto& draw : draws) for (const auto& colour : colours) {
			sState = draw.state;
			for (u32 i = 0; i < 4; ++i) sState.stages[i] = stages[i];
			for (u32 i = 0; i < 3; ++i) { sState.texGens[i] = gens[i]; sState.textures[i] = samplers[i]; }
			sState.texSource=gens[0].source; sState.texType=gens[0].type; sState.texMatrix=gens[0].matrix;
			Mtx identity = {{1,0,0,0},{0,1,0,0},{0,0,0,1}};
			Mtx reflection = {{0.5f,0,0,0.5f},{0,0.5f,0,0.5f},{0,0,0,1}};
			GXLoadTexMtxImm(identity,GX_TEXMTX0,GX_MTX2x4);
			for (u32 i = 2; i < 10; ++i) GXLoadTexMtxImm(reflection,GX_TEXMTX0+i*3,GX_MTX2x4);
			GXSetTevColorS10(GX_TEVREG0,colour);
			GXSetChanMatColor(GX_COLOR0A0,(GXColor){255,255,255,255});
			GXSetZMode(GX_TRUE,GX_LEQUAL,GX_FALSE); GXSetBlendMode(GX_BM_BLEND,GX_BL_SRCALPHA,GX_BL_INVSRCALPHA,GX_LO_COPY);
			GXSetAlphaCompare(GX_ALWAYS,0,GX_AOP_AND,GX_ALWAYS,0); GXSetFog(GX_FOG_NONE,0,0,0,0,(GXColor){}); GXSetColorUpdate(GX_TRUE);
			bindMaterialTexture(samplers[0]); resetDraws(); GXCallDisplayList(const_cast<u8*>(draw.list),draw.bytes);
			assert(drawCalls == 3 && materialDraws.size() == 3);
			assert(materialDraws[0].function == GU_TFX_BLEND && materialDraws[0].components == GU_TCC_RGB);
			assert(materialDraws[1].pass == MaterialAlpha && materialDraws[2].pass == MaterialAdd);
			assert(materialDraws[0].pixels != materialDraws[1].pixels && materialDraws[1].pixels != materialDraws[2].pixels);
			assert(sState.materialPass == 0 && sState.texSource == gens[0].source);
		}
		if (!frame) decoded = sTimings.decodedVertices;
		else assert(sTimings.decodedVertices == decoded && sTimings.textureMisses == misses);
	}
	sceGuSync(GU_SYNC_FINISH,GU_SYNC_WHAT_DONE); recordingTextureReads = recordMaterials = false;
	printf("%s: authored sphere/decal/reflection samplers, all 3 colors; steady multipass frames have zero geometry rebuilds/texture misses\n",path);
	clearMeshCache(); meshCacheGpuIdle(); for (auto& texture : sTextureCache) releaseTexture(texture);
}

void particleColours()
{
	resetState();
	resetDraws();
	GXSetTevOp(GX_TEVSTAGE0, GX_MODULATE);
	GXSetTevAlphaIn(GX_TEVSTAGE0, GX_CA_ZERO, GX_CA_TEXA, GX_CA_A0, GX_CA_ZERO);
	GXSetTevColor(GX_TEVREG0, (GXColor){255, 96, 32, 128});
	GXSetTevColor(GX_TEVREG1, (GXColor){0, 0, 0, 0});
	// Billboard, child (with irrelevant raster colour), and crossed quads.
	for (int kind = 0; kind < 3; ++kind) {
		GXBegin(GX_QUADS, GX_VTXFMT0, kind == 2 ? 8 : 4);
		for (int i = 0; i < (kind == 2 ? 8 : 4); ++i) {
			GXPosition3f32(i & 1 ? 25 : -25, i & 2 ? -25 : 25, i >= 4 ? 25 : 0);
			if (kind == 1) GXColor4u8(0, 0, 0, 0);
			GXTexCoord2f32(i & 1, (i >> 1) & 1);
		}
		GXEnd();
	}
	assert(drawCalls == 3 && triangles.size() == 24);
	for (const auto& vertex : triangles) assert(vertex.colour == GU_RGBA(255, 96, 32, 128));
	// Restoring ordinary blending must restore raster colours too.
	GXSetTevOp(GX_TEVSTAGE0, GX_MODULATE);
	GXBegin(GX_TRIANGLES, GX_VTXFMT0, 3);
	for (int i = 0; i < 3; ++i) {
		GXPosition3f32(i, 0, 0);
		GXColor4u8(10, 20, 30, 255);
	}
	GXEnd();
	assert(triangles.back().colour == GU_RGBA(10, 20, 30, 255));
	GXSetTevAlphaIn(GX_TEVSTAGE0, GX_CA_ZERO, GX_CA_RASA, GX_CA_TEXA, GX_CA_ZERO);
	assert(!sState.particleColourEnabled);
}

// Until TEV lighting is implemented end-to-end, preserve the title's
// material tint and FIFO alpha rather than applying partial CPU lighting.
void titleColourCompatibility()
{
	resetState(); resetDraws();
	GXSetChanCtrl(GX_COLOR0, GX_TRUE, GX_SRC_REG, GX_SRC_REG, GX_LIGHT0, GX_DF_CLAMP, GX_AF_SPOT);
	GXSetChanCtrl(GX_ALPHA0, GX_FALSE, GX_SRC_REG, GX_SRC_REG, GX_LIGHT0, GX_DF_CLAMP, GX_AF_NONE);
	GXSetChanMatColor(GX_COLOR0A0, (GXColor){255,255,229,255});
	// Black TEV environment/konst writes must not replace raster material
	// color, including after a particle pass immediately before HUD rendering.
	GXSetTevColor(GX_TEVREG0, (GXColor){0,0,0,0});
	GXSetTevColor(GX_TEVREG1, (GXColor){0,0,0,0});
	GXSetTevKColor(GX_KCOLOR3, (GXColor){0,0,0,0});
	GXBegin(GX_TRIANGLES, GX_VTXFMT0, 3);
	for (int i = 0; i < 3; ++i) GXPosition3f32(i, 0, 0);
	GXEnd();
	for (const auto& vertex : triangles) assert(vertex.colour == GU_RGBA(255,255,229,255));
	// A transparent overlay must retain the submitted vertex alpha.
	resetDraws();
	GXSetChanCtrl(GX_COLOR0A0, GX_FALSE, GX_SRC_VTX, GX_SRC_VTX, 0, GX_DF_NONE, GX_AF_NONE);
	GXBegin(GX_QUADS, GX_VTXFMT0, 4);
	for (int i = 0; i < 4; ++i) {
		GXPosition3f32(i & 1, i >> 1, 0);
		GXColor4u8(0,0,0,0);
	}
	GXEnd();
	for (const auto& vertex : triangles) assert(vertex.colour == 0);
}

void reflectionCoordinates()
{
	resetState(); resetDraws();
	// Same scale and half-texture translation used by DGX's hull reflection.
	Mtx reflection = {{0.5f,0,0,0.5f},{0,0.5f,0,0.5f},{0,0,0,1}};
	GXLoadTexMtxImm(reflection, GX_TEXMTX0, GX_MTX2x4);
	GXSetTexCoordGen2(GX_TEXCOORD0, GX_TG_MTX3X4, GX_TG_NRM, GX_TEXMTX0, GX_FALSE, GX_PTIDENTITY);
	f32 positions[][3] = {{10,20,30},{20,30,40},{30,40,50}};
	f32 normals[][3] = {{-1,0,0},{0,1,0},{1,0,0}};
	GXSetVtxDesc(GX_VA_POS, GX_INDEX8);
	GXSetVtxDesc(GX_VA_NRM, GX_INDEX8);
	GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
	GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_NRM, GX_NRM_XYZ, GX_F32, 0);
	GXSetArray(GX_VA_POS, positions, sizeof(positions[0]));
	GXSetArray(GX_VA_NRM, normals, sizeof(normals[0]));
	u8 list[] = {GX_TRIANGLES,0,3, 0,0, 1,1, 2,2};
	compareList(list, sizeof(list));
	assert(triangles[0].u == 0 && triangles[0].v == 0.5f);
	assert(triangles[1].u == 0.5f && triangles[1].v == 1);
	assert(triangles[2].u == 1 && triangles[2].v == 0.5f);
	// The normal is the first vector of an NBT entry; tangent/binormal aren't UVs.
	f32 nbt[][9] = {{-1,0,0, 1,0,0, 0,1,0},{0,1,0, 1,0,0, 0,1,0},{1,0,0, 1,0,0, 0,1,0}};
	GXSetVtxDesc(GX_VA_NRM, GX_NONE); GXSetVtxDesc(GX_VA_NBT, GX_INDEX8);
	GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_NBT, GX_NRM_NBT, GX_F32, 0);
	GXSetArray(GX_VA_NBT, nbt, sizeof(nbt[0]));
	compareList(list, sizeof(list));
	assert(triangles[2].u == 1 && triangles[2].v == 0.5f);
	resetDraws();
	GXBegin(GX_TRIANGLES, GX_VTXFMT0, 3);
	for (u32 i = 0; i < 3; ++i) {
		GXPosition3f32(positions[i][0], positions[i][1], positions[i][2]);
		GXNormal3f32(normals[i][0], normals[i][1], normals[i][2]);
		GXTexCoord2f32(0,0); // Generated coordinates take precedence over FIFO UVs.
	}
	GXEnd();
	assert(triangles[1].u == 0.5f && triangles[1].v == 1);
	// Returning to ordinary title/UI UVs must stop normal-based generation.
	GXSetTexCoordGen2(GX_TEXCOORD0, GX_TG_MTX3X4, GX_TG_TEX0, GX_IDENTITY, GX_FALSE, GX_PTIDENTITY);
	resetDraws(); GXBegin(GX_TRIANGLES, GX_VTXFMT0, 3);
	for (u32 i = 0; i < 3; ++i) { GXPosition3f32(i,0,0); GXNormal3f32(1,0,0); GXTexCoord2f32(0.2f,0.3f); }
	GXEnd();
	assert(triangles[0].u == 0.2f && triangles[0].v == 0.3f);
}

void onionMaterialTint()
{
	resetState(); resetDraws();
	GXSetTevColorIn(GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_C0, GX_CC_RASC, GX_CC_ZERO);
	GXSetTevColorOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_FALSE, GX_TEVPREV);
	// Secondary/specular stages and later register writes must not erase C0.
	GXSetTevColorIn(GX_TEVSTAGE1, GX_CC_ZERO, GX_CC_CPREV, GX_CC_ONE, GX_CC_RASC);
	GXSetChanMatColor(GX_COLOR0A0, (GXColor){255,255,255,255});
	for (GXColorS10 tint : {(GXColorS10){255,40,20,255}, (GXColorS10){255,220,0,255}, (GXColorS10){20,60,255,255}}) {
		GXSetTevColorS10(GX_TEVREG0, tint);
		GXSetTevColorS10(GX_TEVREG1, (GXColorS10){0,0,0,0});
		GXSetTevColorS10(GX_TEVREG2, (GXColorS10){0,0,0,0});
		resetDraws(); GXBegin(GX_TRIANGLES, GX_VTXFMT0, 3);
		for (int i=0; i<3; ++i) { GXPosition3f32(i,0,0); GXColor4u8(255,255,255,128); }
		GXEnd();
		for (const auto& vertex : triangles) assert(vertex.colour == GU_RGBA(tint.r,tint.g,tint.b,128));
	}
	// Indexed geometry must apply the tint once, even with reused triangle indices.
	f32 positions[][3] = {{0,0,0},{1,0,0},{1,1,0},{0,1,0}};
	GXSetVtxDesc(GX_VA_POS, GX_INDEX8);
	GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
	GXSetArray(GX_VA_POS, positions, sizeof(positions[0]));
	u8 list[] = {GX_QUADS,0,4, 0,1,2,3};
	GXSetTevColorS10(GX_TEVREG0, (GXColorS10){128,64,32,255});
	compareList(list,sizeof(list));
	for (const auto& vertex : triangles) assert(vertex.colour == GU_RGBA(128,64,32,255));
	GXSetTevColorS10(GX_TEVREG0, (GXColorS10){-100,512,255,255});
	assert(prepareMaterialTint());
	assert(materialTint(0xffffffff) == GU_RGBA(0,255,255,255));
	// Restore the title's ordinary modulate state with no tint leaking into it.
	GXSetTevOp(GX_TEVSTAGE0, GX_MODULATE);
	assert(!prepareMaterialTint());
}

// Compare every byte value against the previous arithmetic, including signed
// S10 endpoints, all scales, alpha preservation, and cached-state changes.
void materialTintLookup()
{
	resetState();
	GXSetTevColorIn(GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_C0, GX_CC_RASC, GX_CC_ZERO);
	for (GXTevScale scale : {GX_CS_SCALE_1, GX_CS_SCALE_2, GX_CS_SCALE_4, GX_CS_DIVIDE_2}) {
		GXSetTevColorOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, scale, GX_FALSE, GX_TEVPREV);
		for (int tint = -1024; tint <= 1023; ++tint) {
			GXSetTevColorS10(GX_TEVREG0, (GXColorS10){(s16)tint,(s16)(1023-tint-1024),(s16)(tint/2),255});
			assert(prepareMaterialTint());
			assert(prepareMaterialTint()); // Reusing the same table must be identical.
			for (u32 input = 0; input < 256; ++input) {
				u32 colour = GU_RGBA(input, 255-input, input ^ 85, input);
				u32 expected = colour & 0xff000000;
				const s16 components[] = {sState.tevColour0.r,sState.tevColour0.g,sState.tevColour0.b};
				for (u32 c = 0; c < 3; ++c) {
					s32 value = ((colour >> (c*8)) & 255) * (s32)components[c];
					if (scale == GX_CS_DIVIDE_2) value /= 2;
					else value *= 1 << (u32)scale;
					value /= 255;
					expected |= (u32)MAX(0, MIN(255, value)) << (c*8);
				}
				assert(materialTint(colour) == expected);
			}
		}
	}
	GXSetTevColorOp(GX_TEVSTAGE0, GX_TEV_SUB, GX_TB_ZERO, GX_CS_SCALE_1, GX_FALSE, GX_TEVPREV);
	assert(!prepareMaterialTint());
	GXSetTevColorOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ADDHALF, GX_CS_SCALE_1, GX_FALSE, GX_TEVPREV);
	assert(!prepareMaterialTint());
}

void shadowCopies()
{
	resetState();
	Mtx identity = {{1,0,0,0},{0,1,0,0},{0,0,1,0}};
	GXLoadTexMtxImm(identity, GX_TEXMTX0, GX_MTX3x4);
	GXSetTexCoordGen2(GX_TEXCOORD0, GX_TG_MTX2X4, GX_TG_POS, GX_TEXMTX0, GX_FALSE, GX_PTIDENTITY);
	PspGxVertex vertex = {};
	generateTexCoord(vertex, 0.25f,0.75f,2);
	assert(vertex.u == 0.25f && vertex.v == 0.75f);
	GXSetTexCoordGen2(GX_TEXCOORD0, GX_TG_MTX3X4, GX_TG_POS, GX_TEXMTX0, GX_FALSE, GX_PTIDENTITY);
	generateTexCoord(vertex, 0.25f,0.75f,2);
	assert(vertex.u == 0.125f && vertex.v == 0.375f);
	// Validate scaled framebuffer reads, GX tile boundaries and big-endian RGB565.
	std::vector<u32> framebuffer(kBufferWidth*kScreenHeight, GU_RGBA(255,255,255,255));
	std::vector<u8> buffer(16*8*2, 0);
	GXSetTexCopySrc(0,0,640,480); GXSetTexCopyDst(16,8,GX_TF_I8,GX_TRUE);
	copyFramebuffer(buffer.data(), framebuffer.data());
	for (u32 y=0; y<8; ++y) for (u32 x=0; x<16; ++x)
		assert(decodeTexturePixel(buffer.data(),16,GX_TF_I8,x,y) == 0xffffffff);
	for (auto& pixel : framebuffer) pixel = GU_RGBA(255,0,0,255);
	GXSetTexCopyDst(16,8,GX_TF_RGB565,GX_TRUE);
	copyFramebuffer(buffer.data(), framebuffer.data());
	assert(buffer[0] == 0xf8 && buffer[1] == 0);
	for (u32 y=0; y<8; ++y) for (u32 x=0; x<16; ++x)
		assert(decodeTexturePixel(buffer.data(),16,GX_TF_RGB565,x,y) == GU_RGBA(255,0,0,255));
}

void matrixReuse()
{
	resetState();
	modelMatrixUploads = 0;
	loadGuPositionMatrix(0);
	for (u32 i = 0; i < 606; ++i) loadGuPositionMatrix(0);
	assert(modelMatrixUploads == 1);
	Mtx matrix;
	memcpy(matrix, sState.positionMatrices[0], sizeof(matrix));
	GXLoadPosMtxImm(matrix, 0);
	GXSetCurrentMtx(0);
	assert(modelMatrixUploads == 1);
	matrix[0][3] += 1;
	GXLoadPosMtxImm(matrix, 0);
	assert(modelMatrixUploads == 1 && !sState.guPositionMatrixValid);
	loadGuPositionMatrix(0);
	assert(modelMatrixUploads == 2);
	loadGuPositionMatrix(1);
	assert(modelMatrixUploads == 3);
	// Mutating the matrix actually loaded in GU must invalidate it even if
	// GX's current matrix selects a different slot.
	GXLoadPosMtxImm(matrix, 3);
	assert(!sState.guPositionMatrixValid);
	loadGuPositionMatrix(1);
	assert(modelMatrixUploads == 4);
	ScePspFMatrix4 expected = positionMatrix(matrix);
	assert(!memcmp(&expected, &modelMatrix, sizeof(expected)));
	GXSetCurrentMtx(0);
	assert(modelMatrixUploads == 4);
	// Immediate GX draws still load the current matrix before consumption.
	GXBegin(GX_TRIANGLES, GX_VTXFMT0, 3);
	for (int i = 0; i < 3; ++i) GXPosition3f32(i, 0, 0);
	GXEnd();
	assert(modelMatrixUploads == 5);
}

void deferredModelMatrices()
{
	clearMeshCache(); resetState(); resetDraws();
	f32 positions[][3] = {{1,2,3},{4,5,6},{7,8,9}};
	GXSetVtxDesc(GX_VA_PNMTXIDX, GX_DIRECT);
	GXSetVtxDesc(GX_VA_POS, GX_INDEX8);
	GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
	GXSetArray(GX_VA_POS, positions, sizeof(positions[0]));
	u8 rigid[] = {GX_TRIANGLES,0,3, 3,0, 3,1, 3,2};
	u8 skinned[] = {GX_TRIANGLES,0,3, 0,0, 3,1, 0,2};
	assert(drawMeshList(rigid, rigid + sizeof(rigid))); // Warm conversion.
	assert(drawMeshList(skinned, skinned + sizeof(skinned)));
	sState.guPositionMatrixValid = false;
	modelMatrixUploads = 0;
	for (int draw = 0; draw < 33; ++draw) {
		// This slot is edited/selected by GX but the rigid list uses slot one.
		Mtx current;
		memcpy(current, sState.positionMatrices[0], sizeof(current));
		current[0][3] += 1;
		GXSetCurrentMtx(0); GXLoadPosMtxImm(current, 0);
		assert(modelMatrixUploads == u32(draw == 0 ? 0 : 1));
		triangles.clear();
		assert(drawMeshList(rigid, rigid + sizeof(rigid)));
		assert(modelMatrixUploads == 1);
		for (int i = 0; i < 3; ++i) {
			PspGxVertex expected = {}; expected.x = positions[i][0]; expected.y = positions[i][1]; expected.z = positions[i][2];
			transform(expected, positionMatrix(sState.positionMatrices[1]));
			assert(triangles[i].x == expected.x && triangles[i].y == expected.y && triangles[i].z == expected.z);
		}
	}
	// Skinning, a CPU-transformed fallback and a following immediate draw must
	// each consume the correct matrices without relying on eager restoration.
	triangles.clear(); assert(drawMeshList(skinned, skinned + sizeof(skinned)));
	assert(modelMatrixUploads == 2 && !sState.guPositionMatrixValid);
	GXSetCurrentMtx(0);
	GXBegin(GX_TRIANGLES, GX_VTXFMT0, 3);
	for (int i = 0; i < 3; ++i) GXPosition3f32(i,0,0);
	GXEnd(); assert(modelMatrixUploads == 3);
	ScePspFMatrix4 expectedMatrix = positionMatrix(sState.positionMatrices[0]);
	assert(!memcmp(&modelMatrix, &expectedMatrix, sizeof(expectedMatrix)));
	GXBegin(GX_TRIANGLES, GX_VTXFMT0, 3);
	sState.verticesPretransformed = true;
	for (int i = 0; i < 3; ++i) GXPosition3f32(i,0,0);
	GXEnd(); assert(modelMatrixUploads == 4 && !sState.guPositionMatrixValid);
	GXBegin(GX_TRIANGLES, GX_VTXFMT0, 3);
	for (int i = 0; i < 3; ++i) GXPosition3f32(i,0,0);
	GXEnd(); assert(modelMatrixUploads == 5);
	assert(!memcmp(&modelMatrix, &expectedMatrix, sizeof(expectedMatrix)));
	clearMeshCache();
	puts("Deferred model matrices: one upload for 33 rigid draws; skinning, fallback and immediate transitions passed");
}

void textureTransparency()
{
	u8 source[128] = {};
	// Explicit expectations independent of the decoder: both nibbles,
	// block boundaries, opacity ramps and independent IA channels.
	for (u32 value = 0; value < 256; ++value) {
		source[0] = source[32] = value;
		u8 hi = (value >> 4) * 17, lo = (value & 15) * 17;
		assert(decodeTexturePixel(source, 16, GX_TF_I4, 0, 0) == GU_RGBA(hi,hi,hi,hi));
		assert(decodeTexturePixel(source, 16, GX_TF_I4, 1, 0) == GU_RGBA(lo,lo,lo,lo));
		assert(decodeTexturePixel(source, 16, GX_TF_I4, 8, 0) == GU_RGBA(hi,hi,hi,hi));
		assert(decodeTexturePixel(source, 16, GX_TF_I8, 0, 0) == GU_RGBA(value,value,value,value));
		assert(decodeTexturePixel(source, 16, GX_TF_I8, 8, 0) == GU_RGBA(value,value,value,value));
		assert(decodeTexturePixel(source, 16, GX_TF_IA4, 0, 0) == GU_RGBA(lo,lo,lo,hi));
		source[1] = 255 - value;
		assert(decodeTexturePixel(source, 4, GX_TF_IA8, 0, 0) == GU_RGBA(255-value,255-value,255-value,value));
	}
	// Zero-intensity borders contribute no color to alpha-blended particles.
	memset(source, 0, sizeof(source)); source[20] = 255;
	auto* texture = convertTexture(source, 8, 8, GX_TF_I8);
	assert(texture);
	assert(texture->pixels[texturePixelOffset(0,0,8,8)] == 0);
	assert(texture->pixels[texturePixelOffset(4,2,8,8)] == 0xffff);
	releaseTexture(*texture);
	puts("Particle texture alpha: all I4/I8 values, IA independence, block edges and converted transparent borders passed");
}

void textureHeapPressure()
{
	clearMeshCache();
	recordGeometry = false;
	meshCacheGpuIdle();
	for (auto& texture : sTextureCache) releaseTexture(texture);
	resetState(); resetDraws();
	u8 sources[ARRAY_SIZE(sTextureCache) + 4][32];
	for (u32 i = 0; i < ARRAY_SIZE(sources); ++i) memset(sources[i], i + 1, sizeof(sources[i]));
	PspGxTexture* a = convertTexture(sources[0], 8, 4, GX_TF_I8);
	PspGxTexture* b = convertTexture(sources[1], 8, 4, GX_TF_I8);
	assert(a && b);
	PspGxVertex vertex = {0,0,0xffffffff,0,0,0};
	recordingTextureReads = true; sState.textureEnabled = true; sBoundTexture = a;
	submitVertices(&vertex, 1, GU_POINTS);
	assert(a->gpuEpoch == sMeshCacheEpoch && queuedTextureReads.size() == 1);
	const void* pinned = a->pixels;
	const u64 reclaimed = sTimings.textureMemoryEvictions;
	allocationFailures = 1;
	auto* c = convertTexture(sources[2], 8, 4, GX_TF_I8);
	assert(c && !b->pixels && a->pixels == pinned && sTimings.textureMemoryEvictions == reclaimed + 1);
	// Outside an open list exhaustion cannot free GPU-pinned texels.
	c->gpuEpoch = sMeshCacheEpoch;
	allocationFailures = 1;
	assert(!convertTexture(sources[3], 8, 4, GX_TF_I8));
	assert(a->pixels == pinned && c->pixels);
	sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE); meshCacheGpuIdle();
	for (auto& texture : sTextureCache) releaseTexture(texture);
	// Every slot is in flight. All reads must complete before storage reuse.
	sState.listOpen = true;
	for (u32 i = 0; i < ARRAY_SIZE(sTextureCache); ++i) {
		auto* texture = convertTexture(sources[i], 8, 4, GX_TF_I8);
		assert(texture); sBoundTexture = texture;
		submitVertices(&vertex, 1, GU_POINTS);
	}
	assert(queuedTextureReads.size() == ARRAY_SIZE(sTextureCache));
	u64 syncs = sTimings.textureSyncs;
	assert(convertTexture(sources[ARRAY_SIZE(sTextureCache)], 8, 4, GX_TF_I8));
	assert(sTimings.textureSyncs == syncs + 1 && queuedTextureReads.empty());
	sState.listOpen = false; recordingTextureReads = false;
	meshCacheGpuIdle();
	for (auto& texture : sTextureCache) releaseTexture(texture);
	// GXSetNumTexGens must not resurrect the previous image after failure.
	GXTexObjPriv object = {};
	GXInitTexObj(reinterpret_cast<GXTexObj*>(&object), nullptr, 8, 4, GX_TF_I8, GX_CLAMP, GX_CLAMP, GX_FALSE);
	GXLoadTexObj(reinterpret_cast<GXTexObj*>(&object), GX_TEXMAP0);
	GXSetNumTexGens(1); assert(!sState.textureEnabled && sState.textureLoadFailed);
	GXInitTexObj(reinterpret_cast<GXTexObj*>(&object), sources[0], 8, 4, GX_TF_I8, GX_CLAMP, GX_CLAMP, GX_FALSE);
	a = convertTexture(sources[0], 8, 4, GX_TF_I8); assert(a);
	a->source = reinterpret_cast<void*>(uintptr_t(object.image3));
	GXLoadTexObj(reinterpret_cast<GXTexObj*>(&object), GX_TEXMAP0);
	assert(sState.textureEnabled && !sState.textureLoadFailed && sBoundTexture == a);
	meshCacheGpuIdle(); releaseTexture(*a);
	recordGeometry = true;
	puts("Texture heap pressure: idle reclamation, queued-read lifetime, full-cache sync and failed-upload recovery passed");
}

void textureMeshHeapPressure()
{
	clearMeshCache(); resetState(); resetDraws();
	meshCacheGpuIdle(); for (auto& texture : sTextureCache) releaseTexture(texture);
	f32 positions[][3] = {{0,0,0},{1,0,0},{0,1,0}};
	GXSetVtxDesc(GX_VA_POS,GX_INDEX8); GXSetVtxAttrFmt(GX_VTXFMT0,GX_VA_POS,GX_POS_XYZ,GX_F32,0);
	GXSetArray(GX_VA_POS,positions,12);
	u8 oldList[] = {GX_TRIANGLES,0,3,0,1,2}, currentList[] = {GX_TRIANGLES,0,3,2,1,0};
	assert(drawMeshList(oldList,oldList+sizeof(oldList)));
	for (u32 i=0;i<20;++i) meshCacheGpuIdle();
	assert(drawMeshList(currentList,currentList+sizeof(currentList)));
	assert(drawMeshList(currentList,currentList+sizeof(currentList)));
	auto* pinned = findCachedMesh(currentList,sizeof(currentList)); assert(pinned);
	const u8* storage = pinned->storage;
	std::vector<u8> bytes(storage,storage+pinned->allocationBytes);
	u8 images[2][64]; memset(images[0],0x55,64); memset(images[1],0xaa,64);
	auto* retained = convertTexture(images[0],8,8,GX_TF_I8); assert(retained);
	u64 meshReclaims = sTimings.textureMeshReclaims, evictions = sTimings.textureMemoryEvictions;
	allocationFailures = 1;
	assert(convertTexture(images[1],8,8,GX_TF_I8));
	assert(sTimings.textureMeshReclaims == meshReclaims+1 && sTimings.textureMemoryEvictions == evictions);
	assert(retained->pixels && !findCachedMesh(oldList,sizeof(oldList)));
	assert(pinned->storage == storage && !memcmp(storage,bytes.data(),bytes.size()));
	assert(!reclaimStaleMeshesForTexture(1024)); // Fresh/pinned mesh remains live.
	checkMeshCacheTags(); clearMeshCache();
	meshCacheGpuIdle(); for (auto& texture : sTextureCache) releaseTexture(texture);
	puts("Dialogue heap pressure: stale scene meshes reclaimed before texture eviction; current geometry and texture pixels remain live");
}

void swizzledTextures()
{
	const u16 dimensions[][2] = {{1,1}, {4,16}, {16,4}, {8,8}, {13,9}, {32,16}, {64,32}, {512,512}};
	for (const auto& size : dimensions) {
		u32 width = size[0], height = size[1];
		std::vector<u8> source(((width + 7) / 8) * ((height + 3) / 4) * 32);
		for (u32 i = 0; i < source.size(); ++i) source[i] = (i * 37 + i / 11) & 255;
		PspGxTexture* texture = convertTexture(source.data(), width, height, GX_TF_I8);
		assert(texture);
		u32 w = texture->storageWidth, h = texture->storageHeight;
		bool swizzled = w >= 8 && h >= 8;
		// Read the actual output in GE block order, independently of the
		// production offset helper. Check every pixel, including padding.
		for (u32 i = 0; i < w * h; ++i) {
			u32 x = i % w, y = i / w;
			if (swizzled) {
				u32 block = i / 64;
				x = (block % (w / 8)) * 8 + i % 8;
				y = (block / (w / 8)) * 8 + (i % 64) / 8;
			}
			u16 expected = 0;
			if (x < width && y < height) {
				u32 c = decodeTexturePixel(source.data(), width, GX_TF_I8, x, y);
				expected = rgbaTo4444(c & 255, (c >> 8) & 255, (c >> 16) & 255, c >> 24);
			}
			assert(texture->pixels[i] == expected);
		}
		releaseTexture(*texture);
	}
}

void textureAssetTest(const char* path)
{
	std::ifstream file(path, std::ios::binary);
	assert(file.good());
	std::vector<u8> data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
	assert(data.size() >= 32);
	u32 format = data[0], width = (data[2] << 8) | data[3], height = (data[4] << 8) | data[5];
	const u8* offset = data.data() + 28;
	u32 imageOffset = readBig32(offset);
	assert(imageOffset < data.size());
	const u8* image = data.data() + imageOffset;
	assert(format == GX_TF_I4 || format == GX_TF_I8 || format == GX_TF_IA4 || format == GX_TF_RGB5A3);
	meshCacheGpuIdle();
	auto* texture = convertTexture(image, width, height, GXTexFmt(format));
	assert(texture);
	u32 transparent = 0, visible = 0;
	for (u32 y = 0; y < height; ++y) for (u32 x = 0; x < width; ++x) {
		u32 r, g, b, a;
		if (format == GX_TF_RGB5A3) {
			u32 block = (y/4 * ((width+3)/4) + x/4) * 32;
			u32 pixel = block + (y%4 * 4 + x%4) * 2;
			assert(imageOffset + pixel + 1 < data.size());
			u32 word = (image[pixel] << 8) | image[pixel+1];
			if (word & 0x8000) {
				r = ((word >> 10) & 31) * 255 / 31;
				g = ((word >> 5) & 31) * 255 / 31;
				b = (word & 31) * 255 / 31; a = 255;
			} else {
				r = ((word >> 8) & 15) * 17; g = ((word >> 4) & 15) * 17; b = (word & 15) * 17;
				a = ((word >> 12) & 7) * 255 / 7;
			}
		} else {
			u32 tileHeight = format == GX_TF_I4 ? 8 : 4;
			u32 block = (y/tileHeight * ((width+7)/8) + x/8) * 32;
			u32 pixel = y%tileHeight * 8 + x%8;
			u32 address = block + (format == GX_TF_I4 ? pixel/2 : pixel);
			assert(imageOffset + address < data.size());
			u8 word = image[address];
			if (format == GX_TF_I4) r = g = b = a = ((pixel&1) ? word&15 : word>>4) * 17;
			else if (format == GX_TF_I8) r = g = b = a = word;
			else { r = g = b = (word&15) * 17; a = (word>>4) * 17; }
		}
		// Compare the actual stored 4444 texel, including the PSP's precision.
		u16 expected = ((a>>4)<<12) | ((b>>4)<<8) | ((g>>4)<<4) | (r>>4);
		u16 actual = texture->pixels[texturePixelOffset(x,y,texture->storageWidth,texture->storageHeight)];
		assert(actual == expected);
		if (!(actual & 0xf000)) ++transparent;
		if ((actual & 0xf000) && (actual & 0x0fff)) ++visible;
	}
	assert(transparent && visible);
	printf("%s: %ux%u BTI matches independent pixel reference; %u transparent, %u visible pixels\n", path,width,height,transparent,visible);
	releaseTexture(*texture);
}

u32 decodeNativeDxt(const PspGxTexture& texture, u32 x, u32 y)
{
	// Independent PSP layout/GE decode oracle: little-endian endpoints after
	// four low-bit-first selector rows; linear rows of 4x4 blocks.
	const u8* bytes = reinterpret_cast<const u8*>(texture.pixels);
	const u8* block = bytes + (y/4 * (texture.storageWidth/4) + x/4) * 8;
	u32 endpoint[2] = {u32(block[4] | block[5]<<8), u32(block[6] | block[7]<<8)};
	u32 index = (block[y%4] >> (2*(x%4))) & 3;
	if (endpoint[0] <= endpoint[1] && index == 3) return 0;
	u32 channels[3];
	for (u32 channel = 0; channel < 3; ++channel) {
		u32 shift = channel == 0 ? 11 : channel == 1 ? 5 : 0;
		u32 mask = channel == 1 ? 63 : 31, expand = channel == 1 ? 2 : 3;
		u32 a = ((endpoint[0] >> shift) & mask) << expand;
		u32 b = ((endpoint[1] >> shift) & mask) << expand;
		channels[channel] = index == 0 ? a : index == 1 ? b : endpoint[0] <= endpoint[1] ? (a+b)/2
		    : index == 2 ? (2*a+b)/3 : (a+2*b)/3;
	}
	return GU_RGBA(channels[0],channels[1],channels[2],255);
}

void compressedTextureFormats()
{
	u32 pixelsChecked = 0;
	for (const auto& size : std::vector<std::array<u16,2>>{{8,8},{12,20},{16,8},{64,32},{512,512},{1024,64},{1024,1024},{2048,32},{4096,8},{7,13}}) {
		u32 width = size[0], height = size[1];
		std::vector<u8> input(((width+7)/8) * ((height+7)/8) * 32);
		// Unique block colors, both endpoint orderings and selector patterns.
		for (u32 i = 0; i < input.size(); ++i) input[i] = (i * 37 + i/23) & 255;
		meshCacheGpuIdle();
		auto* texture = convertTexture(input.data(), width, height, GX_TF_CMPR); assert(texture);
		bool compressed = width >= 8 && height >= 8 && width <= 512 && height <= 512 && !(width&3) && !(height&3);
		assert(texture->nativeFormat == (compressed ? GU_PSM_DXT1 : GU_PSM_4444));
		assert(texture->byteCount == u32(texture->storageWidth)*texture->storageHeight * (compressed ? 1 : 4)/2);
		u32 step = 1; while ((width+step-1)/step > 512 || (height+step-1)/step > 512) step *= 2;
		for (u32 y = 0; y < texture->storageHeight; ++y) for (u32 x = 0; x < texture->storageWidth; ++x) {
			u32 source = x < texture->activeWidth && y < texture->activeHeight
			    ? decodeTexturePixel(input.data(), width, GX_TF_CMPR, x*step, y*step) : 0;
			if (compressed) {
				u32 actual = decodeNativeDxt(*texture,x,y);
				assert((actual>>24) == (source>>24));
				for (u32 channel = 0; channel < 3; ++channel)
					assert(abs(int((actual>>(channel*8))&255)-int((source>>(channel*8))&255)) <= 7);
			} else {
				u16 expected = rgbaTo4444(source&255,(source>>8)&255,(source>>16)&255,source>>24);
				assert(texture->pixels[texturePixelOffset(x,y,texture->storageWidth,texture->storageHeight)] == expected);
			}
			++pixelsChecked;
		}
		GXTexObjPriv object = {};
		GXInitTexObj(reinterpret_cast<GXTexObj*>(&object), input.data(), width, height, GX_TF_CMPR, GX_REPEAT, GX_REPEAT, GX_FALSE);
		texture->source = reinterpret_cast<void*>(uintptr_t(object.image3));
		GXLoadTexObj(reinterpret_cast<GXTexObj*>(&object), GX_TEXMAP0);
		assert(movieFormat == int(texture->nativeFormat));
		assert(textureSwizzleMode == (compressed ? GU_FALSE : textureSwizzled(texture->storageWidth,texture->storageHeight)));
		meshCacheGpuIdle(); releaseTexture(*texture);
	}
	printf("CMPR uploads: %u native/sampled texels preserve selectors, endpoint order, alpha, padding, dimensions and bindings\n", pixelsChecked);
}

void textureModelReplay(const char* path)
{
	std::ifstream file(path, std::ios::binary); assert(file.good());
	Reader r; r.data.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
	struct Image { const u8* data; u16 width,height; GXTexFmt format; };
	std::vector<Image> images;
	const GXTexFmt formats[] = {GX_TF_RGB565,GX_TF_CMPR,GX_TF_RGB5A3,GX_TF_I4,GX_TF_I8,GX_TF_IA4,GX_TF_IA8,GX_TF_RGBA8};
	while (r.pos+8 <= r.data.size()) {
		u32 chunk = r.read32(), bytes = r.read32(), next = r.pos+bytes;
		if (chunk == 0xffff) break;
		if (chunk == 0x20) {
			u32 count = r.read32(); r.align();
			for (u32 i = 0; i < count; ++i) {
				u16 width = r.read16(), height = r.read16(); u32 format = r.read32();
				for (u32 j = 0; j < 5; ++j) r.read32();
				u32 size = r.read32(); assert(format < ARRAY_SIZE(formats) && r.pos+size <= r.data.size());
				images.push_back({r.data.data()+r.pos,width,height,formats[format]}); r.pos += size;
			}
		}
		r.pos = next; r.align();
	}
	assert(!images.empty());
	meshCacheGpuIdle(); for (auto& texture : sTextureCache) releaseTexture(texture);
	textureResidentBytes = []() -> size_t { return sTextureCacheBytes; };
	textureAllocationBudget = 6 * 1024 * 1024; // Below observed PSP residency pressure.
	u64 misses = 0, evictions = 0, syncs = 0; u32 oldBytes = 0;
	for (u32 frame = 0; frame < 5; ++frame) {
		meshCacheGpuIdle();
		if (frame == 1) { misses = sTimings.textureMisses; evictions = sTimings.textureMemoryEvictions; syncs = sTimings.textureSyncs; }
		for (const auto& image : images) {
			auto* texture = convertTexture(image.data,image.width,image.height,image.format); assert(texture);
			texture->gpuEpoch = sMeshCacheEpoch;
			if (frame == 0) {
				oldBytes += u32(texture->storageWidth)*texture->storageHeight*2;
				if (texture->nativeFormat == GU_PSM_DXT1) {
					for (u32 y = 0; y < image.height; ++y) for (u32 x = 0; x < image.width; ++x) {
						u32 expected = decodeTexturePixel(image.data,image.width,image.format,x,y);
						u32 actual = decodeNativeDxt(*texture,x,y);
						assert((expected>>24) == (actual>>24));
						for (u32 channel = 0; channel < 3; ++channel)
							assert(abs(int((expected>>(channel*8))&255)-int((actual>>(channel*8))&255)) <= 7);
					}
				}
			}
		}
	}
	assert(sTimings.textureMisses == misses && sTimings.textureMemoryEvictions == evictions && sTimings.textureSyncs == syncs);
	printf("%s: %zu textures, resident bytes %u -> %u; four steady frames have zero misses/evictions/syncs under 6 MiB texture heap cap\n",
	       path,images.size(),oldBytes,sTextureCacheBytes);
	textureAllocationBudget = 0;
	meshCacheGpuIdle(); for (auto& texture : sTextureCache) releaseTexture(texture);
}

void rasterStateReuse()
{
	resetState();
	rasterCalls = 0;
	u64 reuseStart = sTimings.rasterReuses;
	auto material = []() {
		GXSetZMode(GX_TRUE, GX_LEQUAL, GX_TRUE);
		GXSetCullMode(GX_CULL_BACK);
		GXSetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_COPY);
		GXSetAlphaCompare(GX_GEQUAL, 128, GX_AOP_AND, GX_LEQUAL, 255);
		GXSetColorUpdate(GX_TRUE);
		setGuEnabled(GU_TEXTURE_2D, true);
	};
	material();
	const u32 firstCalls = rasterCalls;
	assert(firstCalls == 11);
	for (u32 i = 1; i < 606; ++i) material();
	assert(rasterCalls == firstCalls);
	assert(sTimings.rasterReuses - reuseStart == 605 * firstCalls);
	assert(guEnabled[GU_DEPTH_TEST] && guEnabled[GU_CULL_FACE] && guEnabled[GU_BLEND]);
	assert(guEnabled[GU_ALPHA_TEST] && guEnabled[GU_TEXTURE_2D]);
	assert(guDepthFunction == guDepthCompare(GX_LEQUAL) && guDepthMask == GU_FALSE);
	assert(guFrontFace == GU_CW && guPixelMask == 0);
	assert(guAlpha[0] == u32(guCompare(GX_GEQUAL)) && guAlpha[1] == 128 && guAlpha[2] == 255);
	assert(guBlend[0] == GU_ADD && guBlend[1] == GU_SRC_ALPHA && guBlend[2] == GU_ONE_MINUS_SRC_ALPHA);
	assert(guBlend[3] == 0 && guBlend[4] == 0);
	// Changing each live parameter must still reach GU, including fixed blend
	// colours and re-enabling tests after disabled material/overlay draws.
	GXSetZMode(GX_FALSE, GX_GREATER, GX_FALSE);
	assert(!guEnabled[GU_DEPTH_TEST] && guDepthMask == GU_TRUE && guDepthFunction == guDepthCompare(GX_GREATER));
	GXSetCullMode(GX_CULL_FRONT); assert(guFrontFace == GU_CCW);
	GXSetCullMode(GX_CULL_NONE); assert(!guEnabled[GU_CULL_FACE]);
	GXSetBlendMode(GX_BM_SUBTRACT, GX_BL_ONE, GX_BL_ONE, GX_LO_COPY);
	assert(guBlend[0] == GU_REVERSE_SUBTRACT && guBlend[3] == 0xffffffff && guBlend[4] == 0xffffffff);
	GXSetBlendMode(GX_BM_NONE, GX_BL_ZERO, GX_BL_ZERO, GX_LO_COPY); assert(!guEnabled[GU_BLEND]);
	GXSetAlphaCompare(GX_ALWAYS, 0, GX_AOP_OR, GX_ALWAYS, 0); assert(!guEnabled[GU_ALPHA_TEST]);
	GXSetColorUpdate(GX_FALSE); assert(guPixelMask == 0xffffffff);
	material();
	// A movie overlay changes actual raster state. The next material must
	// restore it even when its requested GX settings match an earlier draw.
	std::vector<u16> movie(512 * 512);
	sState.listOpen = true;
	PikminPsp::drawMovieFrame(movie.data(), 360, 270, 512);
	assert(!guEnabled[GU_DEPTH_TEST] && !guEnabled[GU_BLEND] && !guEnabled[GU_CULL_FACE] && !guEnabled[GU_ALPHA_TEST]);
	material();
	assert(guEnabled[GU_DEPTH_TEST] && guEnabled[GU_BLEND] && guEnabled[GU_CULL_FACE] && guEnabled[GU_ALPHA_TEST]);
	assert(guDepthMask == GU_FALSE);
	// Direct-list splits preserve GE state; invalidation after a clear must
	// conservatively re-emit every parameter. External bootstrap edits bypass
	// reuse altogether because GX does not own that renderer's GU context.
	sceGuStart(GU_DIRECT, memory);
	u32 before = rasterCalls; material(); assert(rasterCalls == before);
	sState.raster = {};
	material(); assert(rasterCalls == before + firstCalls);
	sState.guInitialised = false;
	before = rasterCalls; material(); material(); assert(rasterCalls == before + 2 * firstCalls);
	printf("Repeated material state: %u GU updates -> %u across 606 draws\n", firstCalls * 606, firstCalls);
}

void sampledMeshTiming()
{
	clearMeshCache(); resetState(); resetDraws();
	f32 positions[][3] = {{0,0,0},{1,0,0},{0,1,0}};
	GXSetVtxDesc(GX_VA_POS, GX_INDEX8);
	GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
	GXSetArray(GX_VA_POS, positions, sizeof(positions[0]));
	u8 list[] = {GX_TRIANGLES,0,3,0,1,2};
	sMeshTimingSequence = 0;
	u64 samples = sTimings.meshTimingSamples, hits = sTimings.meshCacheHits, builds = sTimings.meshKeyBuilds;
	meshClockReads = 0;
	for (u32 i = 0; i < 33; ++i) GXCallDisplayList(list, sizeof(list));
	assert(sTimings.meshTimingSamples - samples == 3);
	assert(meshClockReads == 12); // Four reads only for calls 0, 16 and 32.
	assert(drawCalls == 33 && triangles.size() == 33 * 3);
	assert(sTimings.meshCacheHits - hits == 32);
	assert(sTimings.meshKeyBuilds - builds == 1);
	// Every draw position is selected exactly once over 16 rotated phases.
	for (u32 phase = 0; phase < 16; ++phase) {
		sMeshTimingSequence = phase;
		meshClockReads = 0;
		for (u32 draw = 0; draw < 16; ++draw) {
			u32 before = meshClockReads;
			GXCallDisplayList(list, sizeof(list));
			assert(meshClockReads - before == ((draw + phase) % 16 == 0 ? 4 : 0));
		}
		assert(meshClockReads == 4);
	}
	assert(sTimings.meshKeyBuilds - builds == 1); // Hits never construct a key.
	clearMeshCache();
	puts("Sampled mesh timing clock count, phase rotation and unchanged submissions checks passed");
}

void compiledMeshModeChanges()
{
	clearMeshCache(); resetState(); resetDraws();
	f32 positions[][3] = {{0,0,0},{1,0,0},{0,1,0}};
	GXSetVtxDesc(GX_VA_POS, GX_INDEX8);
	GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
	GXSetArray(GX_VA_POS, positions, sizeof(positions[0]));
	u8 list[] = {GX_TRIANGLES,0,3,0,1,2};
	compareList(list, sizeof(list));
	// Native positions can be reused in 2D, but the compiled 3D command list
	// must not be used. Exercise the original dynamic-format command path.
	sState.transform3D = false;
	recordGeometry = false; resetDraws();
	u64 compiled = sTimings.compiledMeshDraws, hits = sTimings.meshCacheHits;
	for (u32 draw = 0; draw < 33; ++draw) assert(drawMeshList(list, list + sizeof(list)));
	assert(sTimings.compiledMeshDraws == compiled && sTimings.meshCacheHits - hits == 33);
	assert(drawCalls == 33 && deferredDrawCalls == 30);
	recordGeometry = true;
	sState.transform3D = true;
	compareList(list, sizeof(list)); // Restoring 3D reuses the compiled list.
	clearMeshCache();
	puts("Inline compiled mesh words, 2D mode changes, batch boundaries and transient UV submissions checks passed");
}

void liveMeshStateValidation()
{
	// Compare direct validation to the former canonical-key byte comparison.
	// Change each dependency independently, including data intentionally ignored
	// by ordinary UV/indexed-color meshes. No geometry decoding is involved.
	u32 checks = 0;
	PikminPsp::MeshValidationScope scope;
	for (GXTexGenSrc texSource : {GX_TG_TEX0, GX_TG_POS, GX_TG_NRM})
	for (bool selected : {false, true}) for (bool tinted : {false, true})
	for (bool indexed : {false, true})
	for (u32 selector : {u32(GX_TEXMTX2), u32(GX_IDENTITY), 0U}) {
		resetState();
		PikminPsp::bindMeshRevision(123);
		for (u32 i = 0; i < GX_VA_MAX_ATTR; ++i) {
			GXSetVtxDesc((GXAttr)i, (GXAttrType)(i % 4));
			GXSetVtxAttrFmt(GX_VTXFMT0, (GXAttr)i, GX_POS_XYZ, GX_F32, 3);
			GXSetArray((GXAttr)i, memory + i * 64, 12);
		}
		GXSetVtxDesc(GX_VA_CLR0, indexed ? GX_INDEX8 : GX_NONE);
		GXSetVtxDesc(GX_VA_PNMTXIDX, indexed ? GX_DIRECT : GX_NONE);
		GXSetVtxDesc(GX_VA_TEX0MTXIDX, selected ? GX_DIRECT : GX_NONE);
		GXSetTexCoordGen2(GX_TEXCOORD0, GX_TG_MTX3X4, texSource, selector, GX_FALSE, GX_PTIDENTITY);
		sState.multiplyTevColour0 = tinted;
		sState.tevColourOp = GX_TEV_ADD; sState.tevColourBias = GX_TB_ZERO; sState.tevColourScale = GX_CS_SCALE_2;
		sState.tevColour0 = (GXColorS10){-50,100,255,200};
		MeshCacheKey saved; meshCacheKey(saved);
		const PspGxState baseline = sState;
		auto check = [&]() {
			MeshCacheKey current; meshCacheKey(current);
			assert(meshCacheStateMatches(saved, false) == meshBytesEqual(&saved, &current, meshCacheKeyBytes(current)));
			assert(meshCacheStateMatches(saved, true) == meshBytesEqual(&saved, &current, offsetof(MeshCacheKey, textureMatrices)));
			++checks;
			sState = baseline;
		};
		check();
		for (u32 i = 0; i < GX_VA_MAX_ATTR; ++i) {
			GXSetVtxDesc((GXAttr)i, (GXAttrType)((baseline.attributes[i].source + 1) % 4)); check();
			sState.attributes[i].array += 4; check();
			sState.attributes[i].stride += 4; check();
			sState.attributes[i].fraction ^= 1; check();
			sState.attributes[i].count = (GXCompCnt)(baseline.attributes[i].count ^ 1); check();
			sState.attributes[i].componentType = (GXCompType)(baseline.attributes[i].componentType ^ 1); check();
		}
		sState.currentColour ^= 1; check();
		sState.currentPositionMatrix ^= 1; check();
		sState.multiplyTevColour0 = !tinted; check();
		sState.tevColourOp = GX_TEV_SUB; check();
		sState.tevColourBias = GX_TB_ADDHALF; check();
		sState.tevColourScale = GX_CS_SCALE_4; check();
		sState.tevColour0.r += 1; check();
		sState.tevColour0.g += 1; check();
		sState.tevColour0.b += 1; check();
		sState.tevColour0.a += 1; check();
		for (GXTexGenSrc source : {GX_TG_TEX1, GX_TG_POS, GX_TG_NRM}) { sState.texSource = source; check(); }
		sState.texType = GX_TG_MTX2X4; check();
		for (u32 matrix : {u32(GX_TEXMTX0), u32(GX_IDENTITY), 0U}) { sState.texMatrix = matrix; check(); }
		for (u32 i = 0; i < 10; ++i) for (u32 row = 0; row < 3; ++row) for (u32 column = 0; column < 4; ++column) {
			sState.textureMatrices[i][row][column] += 1; check();
		}
		PikminPsp::bindMeshRevision(124); check();
		PikminPsp::bindMeshRevision(0); check();
	}
	// Clearing and list setters update the compact descriptor shadow as well.
	GXClearVtxDesc();
	for (u32 i = 0; i < GX_VA_MAX_ATTR; ++i) assert(sState.attributeSources[i] == GX_NONE && sState.attributes[i].source == GX_NONE);
	GXVtxDescList descriptors[] = {{GX_VA_POS,GX_INDEX16},{GX_VA_TEX0,GX_INDEX8},{GX_VA_NULL,GX_NONE}};
	GXSetVtxDescv(descriptors);
	for (u32 i = 0; i < GX_VA_MAX_ATTR; ++i) assert(sState.attributeSources[i] == sState.attributes[i].source);
	printf("Live mesh validation: %u state mutations match canonical key comparisons; cached draws build no keys\n", checks);
}

void tripleBufferedPresentation()
{
	clearMeshCache(); resetState();
	sState.listOpen = sState.displayEnabled = true;
	sDebugFrameCount = 0; sTimings = {};
	displayVcount = sPresentationRetrace = 100;
	sdkRenderBuffer = nullptr;
	visibleBuffer = sdkDisplayBuffer = reinterpret_cast<void*>(kFrameBytes);
	sSpareFrameBuffer = reinterpret_cast<void*>(kFrameBytes * 2);
	pendingSwap = false;
	guSwapBuffersCallback(swapTripleBuffers);
	recordingPresentation = true;
	const u32 scenarios[][3] = {{0,0,1},{0,0,2},{5,0,1},{0,5,2},{1,0,2},{2,0,2},{0,0,0},{0,4,1},{4,0,2}};
	for (const auto& scenario : scenarios) {
		advanceScanout(scenario[0]);
		gpuRefreshes = scenario[1];
		PikminPsp::setPresentationInterval(scenario[2]);
		u32 before = sPresentationRetrace, waitsBefore = vblankWaits;
		u32 interval = scenario[2] ? scenario[2] : 1;
		u32 elapsed = displayVcount - before + gpuRefreshes;
		presentationEvents.clear();
		void* completed = sdkRenderBuffer;
		GXCopyDisp(nullptr, GX_TRUE);
		assert(sdkDisplayBuffer == completed && sPresentationRetrace == displayVcount);
		assert(vblankWaits - waitsBefore == (elapsed >= interval ? 0 : interval - elapsed));
		assert(presentationEvents[0] == 0 && presentationEvents[1] == 1); // Finish/sync before pacing.
		assert(presentationEvents[presentationEvents.size()-3] == 3);
		assert(presentationEvents[presentationEvents.size()-2] == 4);
		assert(presentationEvents.back() == 5); // Swap/start before clearing the spare buffer.
		assert(sdkDisplayBuffer != sdkRenderBuffer && sSpareFrameBuffer != sdkRenderBuffer
		    && sSpareFrameBuffer != sdkDisplayBuffer);
	}
	recordingPresentation = false;
	guSwapBuffersCallback(nullptr);
	sPresentationInterval = 1;
	puts("Triple-buffered presentation: GPU completion before pacing, no extra wait on late frames, and safe pending scanout checks passed");
}

void streamingUvRefresh()
{
	u32 comparisons = 0;
	for (bool skinned : {false, true}) for (bool selected : {false, true})
	for (GXTexGenType type : {GX_TG_MTX2X4, GX_TG_MTX3X4}) for (bool constantQ : {false, true})
	for (f32 q : {0.0f, -0.0f, 1e-9f, -1e-8f, 1e-8f, 1.0f, 1.000001f, 0.999999f, 2.0f, -2.0f}) {
		resetState();
		GXSetTexCoordGen2(GX_TEXCOORD0, type, GX_TG_NRM, GX_TEXMTX0, GX_FALSE, GX_PTIDENTITY);
		GXSetVtxDesc(GX_VA_TEX0MTXIDX, selected ? GX_DIRECT : GX_NONE);
		for (u32 i = 0; i < 10; ++i) {
			Mtx matrix = {{0.5f,0.25f,-0.5f,0.5f},{-0.25f,0.5f,0.25f,-0.5f},{0,0,0,q}};
			if (!constantQ) { matrix[2][0] = 0.25f; matrix[2][1] = -0.5f; }
			matrix[0][3] += i * 0.0625f;
			GXLoadTexMtxImm(matrix, GX_TEXMTX0 + i * 3, GX_MTX3x4);
		}
		const u32 count = 7, stride = skinned ? sizeof(PspGxSkinnedVertex) : sizeof(PspGxVertex);
		std::vector<u8> source(count * stride), expected(count * stride), actual(count * stride);
		MeshTexCoordInput inputs[count];
		for (u32 i = 0; i < count; ++i) {
			u32 offset = skinned ? offsetof(PspGxSkinnedVertex, vertex) : 0;
			if (skinned) {
				auto* v = reinterpret_cast<PspGxSkinnedVertex*>(source.data() + i * stride);
				for (u32 b = 0; b < 8; ++b) v->weights[b] = b == i ? 128 : 0;
			}
			auto* v = reinterpret_cast<PspGxVertex*>(source.data() + i * stride + offset);
			*v = {0.125f,-0.25f,0xff405060 + i,f32(i),f32(i+1),f32(i+2)};
			inputs[i] = {f32(i)*0.5f, f32(i)*-0.25f, f32(i)*0.125f,
			    selected ? u32(GX_TEXMTX0) + i * 4 : u32(GX_TEXMTX0)};
			if (i == 5) inputs[i].matrix = GX_IDENTITY;
			if (i == 6) inputs[i].matrix = 29;
		}
		memcpy(expected.data(), source.data(), source.size());
		for (u32 i = 0; i < count; ++i) {
			auto* v = reinterpret_cast<PspGxVertex*>(expected.data() + i * stride + (skinned ? offsetof(PspGxSkinnedVertex, vertex) : 0));
			generateTexCoord(*v, inputs[i].x, inputs[i].y, inputs[i].z, GX_TG_NRM, inputs[i].matrix);
		}
		refreshMeshVertices(actual.data(), source.data(), inputs, count, skinned);
		assert(!memcmp(expected.data(), actual.data(), actual.size()));
		comparisons += count;
	}
	printf("Streaming UV refresh: %u vertices bit-identical to copy-plus-generation, including projective thresholds, weights and identity selectors\n", comparisons);
}

int main(int argc, char** argv)
{
	setvbuf(stdout, nullptr, _IOLBF, 0);
	tripleBufferedPresentation();
	streamingUvRefresh();
	deferredModelMatrices();
	sampledMeshTiming();
	compiledMeshModeChanges();
	liveMeshStateValidation();
	titleMenuPictureAlpha();
	rasterStateReuse();
	matrixReuse();
	swizzledTextures();
	textureTransparency();
	textureHeapPressure();
	textureMeshHeapPressure();
	compressedTextureFormats();
	resetState();
	sState.texSource = GX_TG_TEX0;
	MeshCacheKey ordinary, changed;
	meshCacheKey(ordinary);
	sState.textureMatrices[0][0][0] += 1;
	meshCacheKey(changed);
	assert(meshBytesEqual(&ordinary, &changed, meshCacheKeyBytes(ordinary)));
	assert(meshCacheKeyBytes(ordinary) < sizeof(ordinary));
	// Unused secondary UV array metadata does not affect decoded vertices,
	// but its source still affects the byte offsets of subsequent attributes.
	sState.attributes[GX_VA_TEX1].stride = 16;
	meshCacheKey(changed);
	assert(meshBytesEqual(&ordinary, &changed, meshCacheKeyBytes(ordinary)));
	GXSetVtxDesc(GX_VA_TEX1, GX_INDEX16);
	meshCacheKey(changed);
	assert(!meshBytesEqual(&ordinary, &changed, meshCacheKeyBytes(ordinary)));
	GXSetVtxDesc(GX_VA_TEX1, GX_NONE);
	sState.texSource = GX_TG_POS;
	sState.texMatrix = GX_TEXMTX0;
	meshCacheKey(ordinary);
	sState.textureMatrices[0][0][0] += 1;
	meshCacheKey(changed);
	assert(!meshBytesEqual(&ordinary, &changed, meshCacheKeyBytes(ordinary)));
	printf("Mesh state key: ordinary %u bytes, single-matrix generated UV %u bytes\n", (u32)offsetof(MeshCacheKey, textureMatrices), meshCacheKeyBytes(changed));
	// All alignment combinations, tails, and mismatch positions. Exact-sized
	// allocations let ASan catch reads past the requested input buffer.
	for (unsigned aOffset = 0; aOffset < 4; ++aOffset)
		for (unsigned bOffset = 0; bOffset < 4; ++bOffset)
			for (unsigned bytes = 0; bytes <= 129; ++bytes) {
				std::vector<u8> a(bytes + aOffset), b(bytes + bOffset);
				for (unsigned i = 0; i < bytes; ++i) a[aOffset + i] = b[bOffset + i] = (u8)(i * 37);
				assert(meshBytesEqual(a.data() + aOffset, b.data() + bOffset, bytes));
				for (unsigned i = 0; i < bytes; ++i) {
					b[bOffset + i] ^= 1;
					assert(!meshBytesEqual(a.data() + aOffset, b.data() + bOffset, bytes));
					b[bOffset + i] ^= 1;
				}
			}
	onionMaterialTint();
	materialTintLookup();
	reflectionCoordinates();
	titleColourCompatibility();
	shadowCopies();
	syntheticLists();
	nativeStripParity();
	sharedMeshVertices();
	meshCacheInvalidation();
	meshHeapPressure();
	sharedMeshArrays();
	revisionedMeshes();
	animatedCachedMeshes();
	meshMaterialVariants();
	animatedTexCoordMeshes();
	nativePositionTextureGeneration();
	nativeUvTextureGeneration();
	nativeNormalTextureGeneration();
	movieFrame();
	particleColours();
	pelletPaletteMaterial();
	nativeMaterialPasses();
	cachedTransientSubmission();
	nativeSpecularPass();
	for (int i = 1; i < argc; ++i) {
		if (strcmp(argv[i], "--texture-model") == 0) {
			assert(i+1 < argc); textureModelReplay(argv[++i]); continue;
		}
		const char* extension = strrchr(argv[i], '.');
		if (extension && strcmp(extension, ".bti") == 0) textureAssetTest(argv[i]);
		else {
			modelTest(argv[i]);
			if (strstr(argv[i],"/objects/pellets/")) pelletTextureLayers(argv[i]);
		}
	}
	if (recordedModels.size() >= 2) {
		std::vector<ModelDraw> combined = recordedModels[0].draws;
		combined.insert(combined.end(), recordedModels[1].draws.begin(), recordedModels[1].draws.end());
		puts("Combined first two models (shared cache working set):");
		benchmarkModels(combined);
	}
	puts("PSP Onion tint, reflection coordinates, title colour, shadow copy, GPU mesh, particle colour, and movie frame checks passed");
}
