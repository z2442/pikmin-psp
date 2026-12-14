// Cached native meshes for the PSP GE. Included once by PspGxBackend.cpp,
// inside its anonymous namespace.
//
// Vertices are stored in draw order and never indexed. Measured on a PSP with
// tools/psp_hw: an indexed 24-byte vertex costs the GE about 254 ns because
// every index is a separate RAM fetch, while the same vertex read sequentially
// costs 65 ns. The indexed fetches also saturated main RAM and starved both
// CPU threads. Skinning costs about 45 ns per declared weight, so a mesh
// declares only the bones it uses. Hardware normals/lighting are nearly free.

enum MeshTexGen { MeshUvRaw, MeshUvMatrix, MeshUvPosition, MeshUvNormal, MeshUvCpu };

// Fully decoded vertex, shared between primitives before stripping.
struct MeshVertex {
	f32 u, v;
	u32 colour;
	f32 normal[3];
	f32 position[3];
	f32 generator[3];
	u16 selector;
	u8 slot;
};

// GU component order: weights, texture, colour, normal, position. Only the
// components a mesh needs are stored. Normals are s16 with a per-mesh scale.
struct MeshFormat {
	u8 weights, weightBytes, colourOffset, normalOffset, positionOffset, size;
	bool colour, normal;

	void initialise(u32 bones, bool hasColour, bool hasNormal) {
		weights = bones > 1 ? bones : 0;
		weightBytes = (weights + 3) & ~3;
		colour = hasColour; normal = hasNormal;
		colourOffset = weightBytes + 8;
		normalOffset = colourOffset + (colour ? 4 : 0);
		positionOffset = normalOffset + (normal ? 8 : 0);
		size = positionOffset + 12;
	}
	int guFormat() const {
		return GU_TEXTURE_32BITF | GU_VERTEX_32BITF | GU_TRANSFORM_3D | (colour ? GU_COLOR_8888 : 0)
		    | (normal ? GU_NORMAL_16BIT : 0) | (weights ? GU_WEIGHT_8BIT | GU_WEIGHTS(weights) : 0);
	}
	void write(u8* out, const MeshVertex& in, f32 normalScale) const {
		if (weights) {
			memset(out, 0, weightBytes);
			out[in.slot] = 128; // Exactly 1.0: GX selects one matrix per vertex.
		}
		memcpy(out + weightBytes, &in.u, 8);
		if (colour) memcpy(out + colourOffset, &in.colour, 4);
		if (normal) {
			s16 n[4] = {};
			for (u32 i = 0; i < 3; ++i) n[i] = s16(lrintf(in.normal[i] * normalScale));
			memcpy(out + normalOffset, n, 8);
		}
		memcpy(out + positionOffset, in.position, 12);
	}
};

// A spatially compact run of strips with its own bounds for view culling.
struct MeshChunk {
	f32 centre[3], radius;
	u32 wordOffset, wordCount, vertexCount, vertexOffset;
};

struct MeshCpuInput { f32 x, y, z; u32 selector; };

// Everything needed to accept or reject a hit stays in one cache line.
struct alignas(64) MeshCacheEntry {
	const u8* list;
	u32 listBytes;
	u32 modelRevision;
	u32 state;        // meshState(): every live input baked into the vertices.
	u32 cpuGenerator; // Nonzero only when UVs need CPU texture generation.
	u8* storage;
	u32 vertexCount, chunkOffset, commandOffset, inputOffset;
	u32 gpuEpoch, lastDrawEpoch, lastUse, allocationBytes;
	s16 tint[3];
	u16 matrixMask;
	f32 normalScale;
	u16 chunkCount, primitiveCount;
	u8 rigidMatrix, selectorBase;
	bool selectorsFollowBones, cullable;
	MeshFormat format;
};

const u32 kMeshCacheLimit = 5 * 1024 * 1024;
const u32 kMeshScratchVertices = sizeof(sTransientVertices) / sizeof(MeshVertex);
// Larger meshes are split so off-screen parts of the terrain cost nothing.
const u32 kMeshClusterTriangles = 144;

MeshCacheEntry sMeshCache[256][8];
struct MeshCacheTag { const u8* list; u32 bytes; };
alignas(64) MeshCacheTag sMeshCacheTags[256][8];

u32 sMeshCacheUse;
PikminPsp::MeshValidationScope* sMeshValidationScope;

MeshCacheTag& meshCacheTag(MeshCacheEntry& entry)
{
	u32 index = &entry - &sMeshCache[0][0];
	return sMeshCacheTags[index / 8][index % 8];
}

void releaseMeshCacheEntry(MeshCacheEntry& entry)
{
	meshCacheTag(entry) = {};
	if (entry.storage) { free(entry.storage); sMeshCacheBytes -= entry.allocationBytes; }
	entry = {};
}

MeshCacheEntry* oldestUnpinnedMesh()
{
	MeshCacheEntry* oldest = nullptr;
	for (auto& set : sMeshCache) for (auto& entry : set)
		if (entry.storage && entry.gpuEpoch != sMeshCacheEpoch && (!oldest || s32(entry.lastUse - oldest->lastUse) < 0)) oldest = &entry;
	return oldest;
}

bool reclaimStaleMeshesForTexture(u32 bytes)
{
	u32 released = 0;
	while (released < bytes) {
		auto* oldest = oldestUnpinnedMesh();
		// Leave recently used geometry alone. Old title/cutscene buffers can
		// otherwise occupy the heap while dialogue starts loading its atlas.
		if (!oldest || sMeshCacheEpoch - oldest->lastDrawEpoch < 20) break;
		released += oldest->allocationBytes;
		releaseMeshCacheEntry(*oldest);
		++sTimings.textureMeshReclaims;
	}
	return released != 0;
}

void clearMeshCache()
{
	bool pinned = false;
	for (auto& set : sMeshCache) for (auto& entry : set)
		if (entry.storage && entry.gpuEpoch == sMeshCacheEpoch) pinned = true;
	if (pinned) { finishGuList(); sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE); meshCacheGpuIdle(); }
	for (auto& set : sMeshCache) for (auto& entry : set) releaseMeshCacheEntry(entry);
	sMeshCacheUse = 0;
}

// Idle geometry (old title models, previous areas) yields to live meshes.
void* allocateMeshMemory(u32 bytes)
{
	for (;;) {
		if (void* result = memalign(64, bytes)) return result;
		MeshCacheEntry* oldest = oldestUnpinnedMesh();
		if (!oldest) return nullptr;
		++sTimings.meshEvictions; ++sTimings.meshMemoryEvictions;
		releaseMeshCacheEntry(*oldest);
	}
}

// --- Live state -----------------------------------------------------------

GXAttr meshNormalAttribute() { return sState.attributes[GX_VA_NBT].source != GX_NONE ? GX_VA_NBT : GX_VA_NRM; }

bool meshHasNormals()
{
	const auto& normal = sState.attributes[meshNormalAttribute()];
	return normal.source != GX_NONE && normal.array && normal.componentType == GX_F32;
}

bool meshVertexColours() { return sState.attributes[GX_VA_CLR0].source != GX_NONE && sState.vertexMaterial && (litMaterial() || !materialColourOverride()); }

// Lit meshes keep authored colours; the GE applies the tint.
bool meshTint() { return !litMaterial() && prepareMaterialTint(); }

// Colour of a mesh without per-vertex colours; a GE register, never baked.
u32 meshUniformColour()
{
	if (materialColourOverride()) return materialPrimaryColour();
	return prepareMaterialTint() ? materialTint(sState.currentColour) : sState.currentColour;
}

bool invertRotation(const Mtx m, f32 (&out)[3][3])
{
	const f32 a = m[1][1]*m[2][2]-m[1][2]*m[2][1], b = m[1][2]*m[2][0]-m[1][0]*m[2][2], c = m[1][0]*m[2][1]-m[1][1]*m[2][0];
	const f32 det = m[0][0]*a + m[0][1]*b + m[0][2]*c;
	if (fabsf(det) < 1e-12f) return false;
	const f32 s = 1.0f / det;
	out[0][0] = a*s; out[0][1] = (m[0][2]*m[2][1]-m[0][1]*m[2][2])*s; out[0][2] = (m[0][1]*m[1][2]-m[0][2]*m[1][1])*s;
	out[1][0] = b*s; out[1][1] = (m[0][0]*m[2][2]-m[0][2]*m[2][0])*s; out[1][2] = (m[0][2]*m[1][0]-m[0][0]*m[1][2])*s;
	out[2][0] = c*s; out[2][1] = (m[0][1]*m[2][0]-m[0][0]*m[2][1])*s; out[2][2] = (m[0][0]*m[1][1]-m[0][1]*m[1][0])*s;
	return true;
}

// Reflections select a texture matrix per bone. The GE generates from the
// skinned (view-space) normal instead, so one matrix works when every bone's
// texture matrix is the same view-space mapping. DGX always builds it so.
bool skinnedNormalMatrix(u32 mask, u32 base, Mtx& out)
{
	bool first = true;
	for (u32 i = 0; i < 10; ++i) {
		if (!(mask & (1U << i))) continue;
		if (!affineTextureGenerator(base + i * 3)) return false;
		const Mtx& texture = sState.textureMatrices[(base - GX_TEXMTX0) / 3 + i];
		const Mtx& bone = sState.positionMatrices[i];
		if (first) {
			f32 inverse[3][3];
			if (!invertRotation(bone, inverse)) return false;
			for (u32 row = 0; row < 2; ++row) {
				for (u32 column = 0; column < 3; ++column)
					out[row][column] = texture[row][0]*inverse[0][column] + texture[row][1]*inverse[1][column] + texture[row][2]*inverse[2][column];
				out[row][3] = texture[row][3];
			}
			first = false;
			continue;
		}
		for (u32 row = 0; row < 2; ++row) {
			if (fabsf(out[row][3] - texture[row][3]) > 0.004f) return false;
			for (u32 column = 0; column < 3; ++column) {
				f32 value = out[row][0]*bone[0][column] + out[row][1]*bone[1][column] + out[row][2]*bone[2][column];
				if (fabsf(value - texture[row][column]) > 0.02f) return false;
			}
		}
	}
	return !first;
}

// Choose how the active texture coordinate is produced and, for the native
// paths, return the matrix the GE applies to the stored component.
MeshTexGen meshTexGen(u32 mask, u32 rigidMatrix, bool selectorsFollowBones, u32 selectorBase, Mtx& matrix)
{
	const bool skinned = (mask & (mask - 1)) != 0;
	if (!sState.textureEnabled || !generatedMeshUv()) return MeshUvRaw;
	const bool selected = sState.attributes[meshUvMatrixAttribute()].source != GX_NONE;
	u32 selector = sState.texMatrix;
	if (!selected && !sState.normalTextureByPosition && (selector < GX_TEXMTX0 || selector >= GX_IDENTITY)) return MeshUvRaw;
	MeshTexGen mode = MeshUvCpu;
	if (hardwareUvTexGen()) mode = MeshUvMatrix;
	else if (hardwarePositionTexGen(skinned)) mode = MeshUvPosition;
	else if (sState.texSource == GX_TG_NRM && sState.transform3D && meshHasNormals() && (!selected || selectorsFollowBones)) {
		const bool byPosition = selected || sState.normalTextureByPosition;
		const u32 base = selected ? selectorBase : sState.texMatrix;
		if (skinned) {
			if (!byPosition || !skinnedNormalMatrix(mask, base, matrix)) return MeshUvCpu;
			matrix[2][0] = matrix[2][1] = matrix[2][2] = 0; matrix[2][3] = 1;
			return MeshUvNormal;
		}
		selector = base + (byPosition ? rigidMatrix * 3 : 0);
		if (affineTextureGenerator(selector)) mode = MeshUvNormal;
	}
	if (mode == MeshUvCpu) return mode;
	memcpy(matrix, sState.textureMatrices[(selector - GX_TEXMTX0) / 3], sizeof(Mtx));
	// GX's 2x4 generator ignores the loaded third row. This matters for DGX
	// projection textures, whose loaded matrix has a projective row.
	matrix[2][0] = matrix[2][1] = matrix[2][2] = 0; matrix[2][3] = 1;
	return mode;
}

// Translucent surfaces keep their authored triangle order. Overlay passes
// must use the same order as their base pass to match its depth exactly.
bool meshOrdered() { return sState.materialPass ? sState.overlayOrdered : (sState.raster.enables & (1U << GU_BLEND)) != 0; }

bool meshNeedsNormals(MeshTexGen mode) { return mode == MeshUvNormal || litMaterial(); }

u32 meshState(MeshTexGen mode)
{
	const bool colours = meshVertexColours();
	const bool tinted = colours && meshTint();
	const bool usesUv = mode == MeshUvRaw ? sState.textureEnabled : mode == MeshUvMatrix || mode == MeshUvCpu;
	return mode | (usesUv ? meshUvAttribute() - GX_VA_TEX0 : 0) << 3 | (meshNormalAttribute() == GX_VA_NBT) << 6
	    | meshNeedsNormals(mode) << 7 | colours << 8 | tinted << 9 | (tinted ? u32(sState.tevColourScale) & 3 : 0) << 10
	    | (sState.attributes[GX_VA_PNMTXIDX].source == GX_NONE ? sState.currentPositionMatrix : 15) << 12
	    | meshOrdered() << 16 | usesUv << 17;
}

u32 meshCpuGenerator(MeshTexGen mode)
{
	if (mode != MeshUvCpu) return 0;
	return 0x80000000U | sState.texMatrix | u32(sState.texType) << 8 | u32(sState.texSource) << 12 | sState.materialTexCoord << 20
	    | sState.normalTextureByPosition << 24 | (sState.attributes[meshUvMatrixAttribute()].source != GX_NONE) << 25;
}

bool meshEntryMatches(const MeshCacheEntry& entry, MeshTexGen mode)
{
	if (entry.state != meshState(mode) || entry.cpuGenerator != meshCpuGenerator(mode)) return false;
	if (!(entry.state & (1U << 9))) return true;
	const auto& tint = sState.tevColour0;
	return entry.tint[0] == tint.r && entry.tint[1] == tint.g && entry.tint[2] == tint.b;
}

u32 meshCacheSet(const u8* list)
{
	uintptr_t address = reinterpret_cast<uintptr_t>(list);
	return ((address >> 5) ^ (address >> 13)) & 255;
}

u32 liveMeshRevision() { return sMeshValidationScope ? u32(sMeshValidationScope->modelRevision) : 0; }

MeshCacheEntry* findCachedMesh(const u8* list, u32 bytes, MeshTexGen& mode, Mtx& matrix)
{
	const u32 revision = liveMeshRevision();
	if (!revision) return nullptr; // Lifetime of the source is unknown.
	bool foundList = false;
	const u32 set = meshCacheSet(list);
	for (u32 way = 0; way < 8; ++way) {
		const MeshCacheTag& tag = sMeshCacheTags[set][way];
		if (tag.list != list || tag.bytes != bytes) continue;
		MeshCacheEntry& entry = sMeshCache[set][way];
		foundList = true;
		if (entry.modelRevision != revision) continue;
		mode = meshTexGen(entry.matrixMask, entry.rigidMatrix, entry.selectorsFollowBones, entry.selectorBase, matrix);
		if (!meshEntryMatches(entry, mode)) continue;
		entry.lastUse = ++sMeshCacheUse; entry.lastDrawEpoch = sMeshCacheEpoch;
		return &entry;
	}
	if (foundList) ++sTimings.meshMissState; else ++sTimings.meshMissAbsent;
	return nullptr;
}

// --- Conversion -----------------------------------------------------------

// Weld identical FIFO records across primitives. The comparison includes all
// attribute indices and matrix selectors, so seams stay seams.
struct MeshVertexSlot { const u8* record; u32 epoch; u16 index; };
MeshVertexSlot sMeshVertexSlots[4096];
u32 sMeshVertexEpoch;

void beginMeshVertexWeld()
{
	if (++sMeshVertexEpoch == 0) {
		memset(sMeshVertexSlots, 0, sizeof(sMeshVertexSlots));
		++sMeshVertexEpoch;
	}
}

u32 weldMeshVertex(const u8* record, u32 stride, u32 nextIndex)
{
	u32 hash = 2166136261U;
	for (u32 i = 0; i < stride; ++i) hash = (hash ^ record[i]) * 16777619U;
	hash ^= hash >> 15;
	// Bounded probing keeps full tables cheap; a missed weld only costs a
	// longer strip.
	for (u32 probe = 0; probe < 16; ++probe) {
		auto& slot = sMeshVertexSlots[(hash + probe) & (ARRAY_SIZE(sMeshVertexSlots) - 1)];
		if (slot.epoch != sMeshVertexEpoch) { slot = {record, sMeshVertexEpoch, u16(nextIndex)}; break; }
		if (memcmp(slot.record, record, stride) == 0) return slot.index;
	}
	return nextIndex;
}

struct MeshTriangle { u16 v[3]; };
struct MeshRun { u16 primitive, count; };
struct MeshRange { u32 triangles, runs, order; }; // End offsets.

struct MeshOrder {
	u16* order;
	MeshRun* runs;
	u32 orderCount, runCount;
	void add(u32 primitive, u32 count) {
		// Separate triangles concatenate; strips need their own PRIM command.
		if (primitive == GU_TRIANGLES && runCount && runs[runCount-1].primitive == GU_TRIANGLES && runs[runCount-1].count + count <= 65535)
			runs[runCount-1].count += count;
		else runs[runCount++] = {u16(primitive), u16(count)};
	}
	// Measured GE cost: about 65 ns per vertex and 20 ns per PRIM command.
	u32 cost() const { return orderCount * 3 + runCount; }
};

struct MeshEdge { u32 key; s32 edge; };

// Greedy strips over shared edges. Triangles keep their winding and none are
// added, dropped or reused; only submission order changes.
void stripMeshTriangles(const MeshTriangle* triangles, u32 count, s32* adjacent, MeshEdge* edges, u32 edgeMask, u8* used, u32* stamps,
                        MeshOrder& out)
{
	for (u32 i = 0; i <= edgeMask; ++i) edges[i].edge = -1;
	auto hash = [&](u32 key) { key *= 2654435761U; return (key ^ key >> 16) & edgeMask; };
	for (u32 t = 0; t < count; ++t) for (u32 e = 0; e < 3; ++e) {
		u32 key = u32(triangles[t].v[e]) << 16 | triangles[t].v[(e+1)%3];
		u32 slot = hash(key);
		while (edges[slot].edge >= 0 && edges[slot].key != key) slot = (slot + 1) & edgeMask;
		if (edges[slot].edge < 0) edges[slot] = {key, s32(t * 3 + e)};
	}
	for (u32 t = 0; t < count; ++t) {
		for (u32 e = 0; e < 3; ++e) {
			u32 key = u32(triangles[t].v[(e+1)%3]) << 16 | triangles[t].v[e];
			u32 slot = hash(key);
			while (edges[slot].edge >= 0 && edges[slot].key != key) slot = (slot + 1) & edgeMask;
			adjacent[t * 3 + e] = edges[slot].edge;
		}
		used[t] = 0; stamps[t] = 0;
	}
	u32 stamp = 0;
	auto walk = [&](u32 triangle, u32 rotation, bool commit) {
		// The first triangle leaves through its second edge, then strips
		// alternate between the two edges on either side of the new vertex.
		u32 length = 1, exit = (rotation + 1) % 3;
		bool odd = true;
		if (commit) {
			for (u32 i = 0; i < 3; ++i) out.order[out.orderCount++] = triangles[triangle].v[(rotation + i) % 3];
			used[triangle] = 1;
		} else stamps[triangle] = stamp;
		for (;;) {
			s32 edge = adjacent[triangle * 3 + exit];
			if (edge < 0) break;
			triangle = u32(edge) / 3;
			if (used[triangle] || (!commit && stamps[triangle] == stamp)) break;
			const u32 entry = u32(edge) % 3;
			if (commit) { used[triangle] = 1; out.order[out.orderCount++] = triangles[triangle].v[(entry + 2) % 3]; }
			else stamps[triangle] = stamp;
			++length;
			exit = (entry + (odd ? 2 : 1)) % 3;
			odd = !odd;
		}
		return length;
	};
	// Start at corners/edges of the surface first so few triangles are orphaned.
	for (u32 degree = 1; degree <= 3; ++degree) for (u32 t = 0; t < count; ++t) {
		if (used[t]) continue;
		if (degree < 3) {
			u32 open = 0;
			for (u32 e = 0; e < 3; ++e) { s32 edge = adjacent[t*3+e]; if (edge >= 0 && !used[u32(edge)/3]) ++open; }
			if (open > degree) continue;
		}
		u32 best = 0, bestLength = 0;
		for (u32 rotation = 0; rotation < 3; ++rotation) {
			++stamp;
			u32 length = walk(t, rotation, false);
			if (length > bestLength) { bestLength = length; best = rotation; }
		}
		u32 before = out.orderCount;
		walk(t, best, true);
		out.add(bestLength == 1 ? GU_TRIANGLES : GU_TRIANGLE_STRIP, out.orderCount - before);
	}
}

// Median splits on the longest axis; leaves are contiguous in the array.
void clusterMeshTriangles(const MeshVertex* vertices, MeshTriangle* triangles, u32 count, u32 base, MeshRange* ranges, u32& rangeCount)
{
	if (count <= kMeshClusterTriangles) { ranges[rangeCount++].triangles = base + count; return; }
	f32 low[3] = {1e30f,1e30f,1e30f}, high[3] = {-1e30f,-1e30f,-1e30f};
	auto centre = [vertices](const MeshTriangle& t, u32 axis) {
		return vertices[t.v[0]].position[axis] + vertices[t.v[1]].position[axis] + vertices[t.v[2]].position[axis];
	};
	for (u32 i = 0; i < count; ++i) for (u32 axis = 0; axis < 3; ++axis) {
		f32 value = centre(triangles[i], axis);
		low[axis] = MIN(low[axis], value); high[axis] = MAX(high[axis], value);
	}
	u32 axis = 0;
	for (u32 i = 1; i < 3; ++i) if (high[i] - low[i] > high[axis] - low[axis]) axis = i;
	const u32 half = count / 2;
	std::nth_element(triangles, triangles + half, triangles + count,
	                 [&](const MeshTriangle& a, const MeshTriangle& b) { return centre(a, axis) < centre(b, axis); });
	clusterMeshTriangles(vertices, triangles, half, base, ranges, rangeCount);
	clusterMeshTriangles(vertices, triangles + half, count - half, base + half, ranges, rangeCount);
}

struct MeshScan { u32 vertices, triangles, primitives, matrixMask; };

bool scanMeshList(const u8* input, const u8* end, const MeshLayout& layout, MeshScan& scan)
{
	scan = {};
	while (input < end) {
		u8 command = *input++;
		if (command == GX_CMD_NOP) continue;
		if (end - input < 2) return false;
		u32 count = readBig16(input);
		u32 indices = triangleIndexCount(command & GX_OPCODE_MASK, count);
		if (!indices || u32(end - input) / layout.stride < count) return false;
		scan.vertices += count;
		scan.triangles += indices / 3;
		++scan.primitives;
		for (u32 i = 0; i < count; ++i) scan.matrixMask |= 1U << meshMatrixIndex(input + i * layout.stride, layout);
		input += count * layout.stride;
	}
	return true;
}

void generateMeshUv(f32& u, f32& v, const f32* source, u32 selector)
{
	if (selector < GX_TEXMTX0 || selector >= GX_IDENTITY) return;
	const Mtx& m = sState.textureMatrices[(selector - GX_TEXMTX0) / 3];
	const f32 x = source[0], y = source[1], z = source[2];
	u = m[0][0]*x + m[0][1]*y + m[0][2]*z + m[0][3];
	v = m[1][0]*x + m[1][1]*y + m[1][2]*z + m[1][3];
	if (sState.texType == GX_TG_MTX3X4) {
		f32 q = m[2][0]*x + m[2][1]*y + m[2][2]*z + m[2][3];
		if (fabsf(q) > 1e-8f) { u /= q; v /= q; }
	}
}

// Decode each distinct FIFO record once. Returns the number of vertices, or
// zero when the list does not fit the scratch buffer.
u32 decodeMeshVertices(const u8* input, const u8* end, const MeshLayout& layout, const u8 (&slots)[10], MeshVertex* vertices, u32 capacity, u16* remap)
{
	const PspGxAttribute& pos = sState.attributes[GX_VA_POS];
	const PspGxAttribute& col = sState.attributes[GX_VA_CLR0];
	const GXAttr uvAttr = meshUvAttribute(), normalAttr = meshNormalAttribute(), selectorAttr = meshUvMatrixAttribute();
	const PspGxAttribute& uv = sState.attributes[uvAttr];
	const PspGxAttribute& normal = sState.attributes[normalAttr];
	const bool hasUv = layout.offset[uvAttr] >= 0 && uv.array, hasNormals = layout.offset[normalAttr] >= 0 && meshHasNormals();
	const bool hasColours = layout.offset[GX_VA_CLR0] >= 0 && col.array && meshVertexColours();
	const bool tinted = hasColours && meshTint();
	u32 count = 0;
	beginMeshVertexWeld();
	while (input < end) {
		u8 command = *input++;
		if (command == GX_CMD_NOP) continue;
		for (u32 i = readBig16(input); i; --i, input += layout.stride) {
			u32 index = weldMeshVertex(input, layout.stride, count);
			*remap++ = index;
			if (index != count) continue;
			if (count == capacity) return 0;
			MeshVertex& out = vertices[count++];
			const f32* xyz = reinterpret_cast<const f32*>(pos.array + meshIndex(input, layout, GX_VA_POS) * pos.stride);
			out.position[0] = xyz[0]; out.position[1] = xyz[1]; out.position[2] = pos.count == GX_POS_XY ? 0.0f : xyz[2];
			out.u = out.v = 0;
			if (hasUv) {
				const f32* st = reinterpret_cast<const f32*>(uv.array + meshIndex(input, layout, uvAttr) * uv.stride);
				out.u = st[0]; out.v = uv.count == GX_TEX_S ? 0.0f : st[1];
			}
			out.normal[0] = out.normal[1] = out.normal[2] = 0;
			if (hasNormals) memcpy(out.normal, normal.array + meshIndex(input, layout, normalAttr) * normal.stride, 12);
			out.colour = 0xffffffff;
			if (hasColours) {
				const u8* rgba = col.array + meshIndex(input, layout, GX_VA_CLR0) * col.stride;
				out.colour = GU_RGBA(rgba[0], rgba[1], rgba[2], rgba[3]);
				if (tinted) out.colour = materialTint(out.colour);
			}
			const u32 matrix = meshMatrixIndex(input, layout);
			out.slot = slots[matrix];
			out.selector = layout.offset[selectorAttr] >= 0 ? meshIndex(input, layout, selectorAttr)
			    : sState.texMatrix + (sState.normalTextureByPosition ? matrix * 3 : 0);
			if (sState.texSource == GX_TG_NRM) memcpy(out.generator, out.normal, 12);
			else if (sState.texSource == GX_TG_POS) memcpy(out.generator, out.position, 12);
			else { out.generator[0] = out.u; out.generator[1] = out.v; out.generator[2] = 0; }
		}
	}
	return count;
}

// The authored primitives in GE form, with each quad/fan as short strips.
void authoredMeshOrder(const u8* input, const u8* end, const MeshLayout& layout, const u16* remap, MeshTriangle* triangles, MeshOrder& out)
{
	while (input < end) {
		u8 primitive = *input++ & GX_OPCODE_MASK;
		if (!primitive) continue;
		u32 count = readBig16(input);
		input += count * layout.stride;
		auto triangle = [&](u32 a, u32 b, u32 c) { *triangles++ = {{remap[a], remap[b], remap[c]}}; };
		if (primitive == GX_TRIANGLESTRIP) {
			for (u32 i = 0; i < count; ++i) out.order[out.orderCount++] = remap[i];
			for (u32 i = 2; i < count; ++i) triangle(i-2+(i&1), i-1-(i&1), i);
			out.add(count == 3 ? GU_TRIANGLES : GU_TRIANGLE_STRIP, count);
		} else if (primitive == GX_QUADS) {
			for (u32 i = 0; i < count; i += 4) {
				for (u32 corner : {1, 2, 0, 3}) out.order[out.orderCount++] = remap[i + corner];
				triangle(i, i+1, i+2); triangle(i, i+2, i+3);
				out.add(GU_TRIANGLE_STRIP, 4);
			}
		} else {
			for (u32 i = 2; i < count; i += primitive == GX_TRIANGLES ? 3 : 1) {
				u32 a = primitive == GX_TRIANGLES ? i-2 : 0, b = i-1, c = i;
				for (u32 corner : {a, b, c}) out.order[out.orderCount++] = remap[corner];
				triangle(a, b, c);
				out.add(GU_TRIANGLES, 3);
			}
		}
		remap += count;
	}
}

MeshCacheEntry* storeMesh(const u8* list, u32 listBytes, const MeshVertex* vertices, const MeshOrder& order, const MeshRange* ranges, u32 rangeCount,
                          const MeshScan& scan, u32 rigidMatrix, u32 bones, MeshTexGen mode, bool follow, u32 selectorBase, bool cullable)
{
	MeshFormat format;
	format.initialise(bones, meshVertexColours(), meshNeedsNormals(mode));
	const u32 vertexBytes = (order.orderCount * format.size + 63) & ~63U;
	const u32 inputOffset = vertexBytes;
	const u32 inputBytes = mode == MeshUvCpu ? order.orderCount * sizeof(MeshCpuInput) + sizeof(Mtx) * 10 : 0;
	const u32 chunkOffset = inputOffset + inputBytes;
	const u32 commandOffset = chunkOffset + rangeCount * sizeof(MeshChunk);
	const u32 commandBytes = (order.runCount + rangeCount * 2) * sizeof(u32);
	const u32 total = (commandOffset + commandBytes + 63) & ~63U;
	if (total > kMeshCacheLimit / 2) { ++sTimings.meshStoreFailures; return nullptr; }
	MeshCacheEntry* slot = nullptr;
	for (auto& entry : sMeshCache[meshCacheSet(list)]) {
		if (!entry.storage) { slot = &entry; break; }
		if (entry.gpuEpoch == sMeshCacheEpoch) continue;
		// A changed model can never match its previous revision again.
		if (entry.list == list && entry.modelRevision != liveMeshRevision()) { slot = &entry; break; }
		if (!slot || s32(entry.lastUse - slot->lastUse) < 0) slot = &entry;
	}
	if (!slot) { ++sTimings.meshStoreFailures; return nullptr; } // Every way is queued on the GE.
	if (slot->storage) { ++sTimings.meshEvictions; releaseMeshCacheEntry(*slot); }
	while (sMeshCacheBytes + total > kMeshCacheLimit) {
		MeshCacheEntry* oldest = oldestUnpinnedMesh();
		if (!oldest) { ++sTimings.meshStoreFailures; return nullptr; }
		++sTimings.meshEvictions;
		releaseMeshCacheEntry(*oldest);
	}
	u8* storage = static_cast<u8*>(allocateMeshMemory(total));
	if (!storage) { ++sTimings.meshStoreFailures; return nullptr; }

	f32 largest = 0;
	if (format.normal) for (u32 i = 0; i < order.orderCount; ++i)
		for (f32 value : vertices[order.order[i]].normal) largest = MAX(largest, fabsf(value));
	const f32 normalScale = largest > 1e-12f ? 32767.0f / largest : 0;
	for (u32 i = 0; i < order.orderCount; ++i) format.write(storage + i * format.size, vertices[order.order[i]], normalScale);
	if (inputBytes) {
		auto* inputs = reinterpret_cast<MeshCpuInput*>(storage + inputOffset);
		for (u32 i = 0; i < order.orderCount; ++i) {
			const MeshVertex& v = vertices[order.order[i]];
			inputs[i] = {v.generator[0], v.generator[1], v.generator[2], v.selector};
			f32 uv[2] = {v.u, v.v};
			generateMeshUv(uv[0], uv[1], v.generator, v.selector);
			memcpy(storage + i * format.size + format.weightBytes, uv, sizeof(uv));
		}
		memcpy(inputs + order.orderCount, sState.textureMatrices, sizeof(sState.textureMatrices));
	}
	auto* chunks = reinterpret_cast<MeshChunk*>(storage + chunkOffset);
	u32* commands = reinterpret_cast<u32*>(storage + commandOffset);
	u32 word = 0, first = 0, run = 0;
	for (u32 i = 0; i < rangeCount; ++i) {
		MeshChunk& chunk = chunks[i];
		const u32 last = ranges[i].order;
		f32 low[3] = {1e30f,1e30f,1e30f}, high[3] = {-1e30f,-1e30f,-1e30f};
		for (u32 v = first; v < last; ++v) for (u32 axis = 0; axis < 3; ++axis) {
			f32 value = vertices[order.order[v]].position[axis];
			low[axis] = MIN(low[axis], value); high[axis] = MAX(high[axis], value);
		}
		f32 radius = 0;
		for (u32 axis = 0; axis < 3; ++axis) chunk.centre[axis] = (low[axis] + high[axis]) * 0.5f;
		for (u32 v = first; v < last; ++v) {
			f32 distance = 0;
			for (u32 axis = 0; axis < 3; ++axis) {
				f32 delta = vertices[order.order[v]].position[axis] - chunk.centre[axis];
				distance += delta * delta;
			}
			radius = MAX(radius, distance);
		}
		chunk.radius = sqrtf(radius);
		chunk.wordOffset = word;
		chunk.vertexCount = last - first;
		chunk.vertexOffset = first * format.size;
		const uintptr_t address = reinterpret_cast<uintptr_t>(storage + first * format.size);
		commands[word++] = 0x10000000 | ((address >> 8) & 0x000f0000);
		commands[word++] = 0x01000000 | (address & 0x00ffffff);
		// The GE advances its vertex pointer past each primitive.
		for (; run < ranges[i].runs; ++run) commands[word++] = 0x04000000 | order.runs[run].primitive << 16 | order.runs[run].count;
		chunk.wordCount = word - chunk.wordOffset;
		first = last;
	}
	sceKernelDcacheWritebackRange(storage, total);

	MeshCacheEntry& entry = *slot;
	entry.list = list; entry.listBytes = listBytes; entry.modelRevision = liveMeshRevision();
	entry.state = meshState(mode); entry.cpuGenerator = meshCpuGenerator(mode);
	entry.storage = storage; entry.vertexCount = order.orderCount;
	entry.chunkOffset = chunkOffset; entry.commandOffset = commandOffset; entry.inputOffset = inputOffset;
	entry.gpuEpoch = 0; entry.lastDrawEpoch = sMeshCacheEpoch; entry.lastUse = ++sMeshCacheUse;
	entry.allocationBytes = total;
	entry.tint[0] = sState.tevColour0.r; entry.tint[1] = sState.tevColour0.g; entry.tint[2] = sState.tevColour0.b;
	entry.matrixMask = scan.matrixMask;
	entry.normalScale = largest * (32768.0f / 32767.0f); // Undoes the GE's s16 normalisation.
	entry.chunkCount = rangeCount; entry.primitiveCount = scan.primitives;
	entry.rigidMatrix = rigidMatrix; entry.selectorBase = selectorBase;
	entry.selectorsFollowBones = follow; entry.cullable = cullable;
	entry.format = format;
	sMeshCacheBytes += total;
	meshCacheTag(entry) = {list, listBytes};
	return &entry;
}

MeshCacheEntry* convertMesh(const u8* list, u32 listBytes, const MeshLayout& layout, const MeshScan& scan, MeshTexGen& mode, Mtx& matrix)
{
	u8 slots[10] = {};
	u32 bones = 0, rigidMatrix = 0;
	for (u32 i = 0; i < 10; ++i) if (scan.matrixMask & (1U << i)) { slots[i] = bones++; rigidMatrix = i; }
	if (bones > 8) return nullptr;
	// Decoded vertices only live until the mesh is stored, so borrow the
	// transient arena without keeping it: nothing here is queued on the GE.
	const u32 capacity = MIN(scan.vertices, MIN(kMeshScratchVertices, 65535U));
	auto* vertices = static_cast<MeshVertex*>(allocateTransientVertices(capacity * sizeof(MeshVertex)));
	if (!vertices) return nullptr;
	const u32 edgeBits = 32 - __builtin_clz(scan.triangles * 6 | 64);
	const u32 orderCapacity = scan.triangles * 3, runCapacity = MAX(scan.triangles, scan.primitives) + 1;
	const u32 rangeCapacity = scan.triangles / (kMeshClusterTriangles / 2) + 2;
	u32 bytes = 0;
	auto reserve = [&bytes](u32 size) { u32 offset = bytes; bytes += (size + 7) & ~7U; return offset; };
	const u32 remapAt = reserve(scan.vertices * sizeof(u16)), triangleAt = reserve(scan.triangles * sizeof(MeshTriangle));
	const u32 orderAt = reserve(orderCapacity * sizeof(u16)), runAt = reserve(runCapacity * sizeof(MeshRun));
	const u32 order2At = reserve(orderCapacity * sizeof(u16)), run2At = reserve(runCapacity * sizeof(MeshRun));
	const u32 rangeAt = reserve(rangeCapacity * sizeof(MeshRange)), adjacentAt = reserve(scan.triangles * 3 * sizeof(s32));
	const u32 usedAt = reserve(scan.triangles), stampAt = reserve(scan.triangles * sizeof(u32));
	const u32 edgeAt = reserve((1U << edgeBits) * sizeof(MeshEdge));
	u8* scratch = static_cast<u8*>(allocateMeshMemory(bytes));
	MeshCacheEntry* entry = nullptr;
	if (scratch) {
		const u8* end = list + listBytes;
		u16* remap = reinterpret_cast<u16*>(scratch + remapAt);
		const u32 uniqueCount = decodeMeshVertices(list, end, layout, slots, vertices, capacity, remap);
		if (uniqueCount) {
			bool follow = sState.attributes[meshUvMatrixAttribute()].source != GX_NONE;
			u8 boneOfSlot[10] = {};
			for (u32 i = 0; i < 10; ++i) if (scan.matrixMask & (1U << i)) boneOfSlot[slots[i]] = i;
			const u32 selectorBase = vertices[0].selector - boneOfSlot[vertices[0].slot] * 3;
			for (u32 i = 0; follow && i < uniqueCount; ++i) follow = vertices[i].selector == selectorBase + boneOfSlot[vertices[i].slot] * 3;
			mode = meshTexGen(scan.matrixMask, rigidMatrix, follow, selectorBase, matrix);

			auto* triangles = reinterpret_cast<MeshTriangle*>(scratch + triangleAt);
			auto* ranges = reinterpret_cast<MeshRange*>(scratch + rangeAt);
			MeshOrder authored = {reinterpret_cast<u16*>(scratch + orderAt), reinterpret_cast<MeshRun*>(scratch + runAt), 0, 0};
			authoredMeshOrder(list, end, layout, remap, triangles, authored);
			MeshOrder* order = &authored;
			MeshOrder stripped = {reinterpret_cast<u16*>(scratch + order2At), reinterpret_cast<MeshRun*>(scratch + run2At), 0, 0};
			u32 rangeCount = 0;
			if (!meshOrdered()) {
				// Repeated welded vertices rasterise nothing.
				u32 kept = 0;
				for (u32 i = 0; i < scan.triangles; ++i) {
					const MeshTriangle t = triangles[i];
					if (t.v[0] != t.v[1] && t.v[1] != t.v[2] && t.v[0] != t.v[2]) triangles[kept++] = t;
				}
				if (bones > 1 || kept < kMeshClusterTriangles * 2) ranges[rangeCount++].triangles = kept;
				else clusterMeshTriangles(vertices, triangles, kept, 0, ranges, rangeCount);
				u32 first = 0;
				for (u32 i = 0; i < rangeCount; ++i) {
					const u32 count = ranges[i].triangles - first;
					stripped.runs += stripped.runCount; // Runs never merge across chunks.
					const u32 before = stripped.runCount; stripped.runCount = 0;
					stripMeshTriangles(triangles + first, count, reinterpret_cast<s32*>(scratch + adjacentAt), reinterpret_cast<MeshEdge*>(scratch + edgeAt),
					                   (1U << (32 - __builtin_clz(count * 6 | 64))) - 1, scratch + usedAt, reinterpret_cast<u32*>(scratch + stampAt), stripped);
					stripped.runs -= before; stripped.runCount += before;
					ranges[i].runs = stripped.runCount; ranges[i].order = stripped.orderCount;
					first = ranges[i].triangles;
				}
				if (rangeCount > 1 || stripped.cost() < authored.cost()) order = &stripped;
			}
			if (order == &authored) { rangeCount = 1; ranges[0] = {0, authored.runCount, authored.orderCount}; }
			if (order->orderCount) entry = storeMesh(list, listBytes, vertices, *order, ranges, rangeCount, scan, rigidMatrix, bones, mode, follow, selectorBase,
			                                         bones == 1 && order->orderCount >= 24);
			sTimings.decodedVertices += uniqueCount;
			if (bones > 1) sTimings.skinnedVertices += uniqueCount;
		}
		free(scratch);
	}
	sTransientUsed = reinterpret_cast<u8*>(vertices) - sTransientVertices;
	return entry;
}

// --- Submission -----------------------------------------------------------

void emitGuWords(const u32* commands, u32 count)
{
#if defined(__mips__)
	u32* output = gu_list->current;
	for (; count >= 4; count -= 4, output += 4, commands += 4) {
		output[0] = commands[0]; output[1] = commands[1]; output[2] = commands[2]; output[3] = commands[3];
	}
	while (count--) *output++ = *commands++;
	gu_list->current = output;
#else
	for (u32 i = 0; i < count; ++i) sceGuSendCommandi(commands[i] >> 24, commands[i] & 0x00ffffff);
#endif
}

void loadMeshMatrices(const MeshCacheEntry& entry)
{
	if (!entry.format.weights) { loadGuPositionMatrix(entry.rigidMatrix); return; }
	loadGuIdentityMatrix(); // Bones already contain the model/view transform.
	u32 slot = 0;
	for (u32 i = 0; i < 10; ++i) if (entry.matrixMask & (1U << i)) {
#if defined(__mips__)
		u32 commands[13];
		modelMatrixCommands(sState.positionMatrices[i], commands);
		commands[0] = 0x2a000000 | slot++ * 12;
		for (u32 word = 1; word < 13; ++word) commands[word] = (commands[word] & 0x00ffffff) | 0x2b000000;
		emitGuWords<13>(commands);
#else
		ScePspFMatrix4 converted = positionMatrix(sState.positionMatrices[i]);
		sceGuBoneMatrix(slot++, &converted);
#endif
	}
}

// View-space sphere against the side planes and the plane through the eye.
struct MeshCuller {
	f32 rows[3][4];
	f32 scale;
	void initialise(const Mtx matrix) {
		memcpy(rows, matrix, sizeof(rows));
		f32 largest = 0;
		for (u32 column = 0; column < 3; ++column)
			largest = MAX(largest, matrix[0][column]*matrix[0][column] + matrix[1][column]*matrix[1][column] + matrix[2][column]*matrix[2][column]);
		scale = sqrtf(largest) * 1.001f;
	}
	bool visible(const MeshChunk& chunk) const {
		const f32* c = chunk.centre;
		const f32 x = rows[0][0]*c[0] + rows[0][1]*c[1] + rows[0][2]*c[2] + rows[0][3];
		const f32 y = rows[1][0]*c[0] + rows[1][1]*c[1] + rows[1][2]*c[2] + rows[1][3];
		const f32 z = rows[2][0]*c[0] + rows[2][1]*c[1] + rows[2][2]*c[2] + rows[2][3];
		const f32 limit = -chunk.radius * scale;
		for (const auto& plane : sState.viewPlanes)
			if (plane[0]*x + plane[1]*y + plane[2]*z + plane[3] < limit) return false;
		return true;
	}
};

// CPU texture generation remains for projective divides, bone-local
// positions and unusual selectors: regenerate the UVs of a transient copy.
const u8* refreshMeshUvs(const MeshCacheEntry& entry)
{
	const auto* inputs = reinterpret_cast<const MeshCpuInput*>(entry.storage + entry.inputOffset);
	if (meshBytesEqual(inputs + entry.vertexCount, sState.textureMatrices, sizeof(sState.textureMatrices))) return entry.storage;
	const u32 size = entry.format.size;
	u8* output = static_cast<u8*>(allocateTransientVertices(entry.vertexCount * size));
	if (!output) return nullptr;
	memcpy(output, entry.storage, entry.vertexCount * size);
	for (u32 i = 0; i < entry.vertexCount; ++i) {
		f32* uv = reinterpret_cast<f32*>(output + i * size + entry.format.weightBytes);
		generateMeshUv(uv[0], uv[1], &inputs[i].x, inputs[i].selector);
	}
	++sTimings.texCoordRefreshes; sTimings.texCoordRefreshVertices += entry.vertexCount;
	sTimings.cpuUvVertices[sState.texSource == GX_TG_POS ? 0 : sState.texSource == GX_TG_NRM ? 1 : 2] += entry.vertexCount;
	return output;
}

bool drawCachedMesh(MeshCacheEntry& entry, MeshTexGen mode, Mtx& matrix)
{
	const auto* chunks = reinterpret_cast<const MeshChunk*>(entry.storage + entry.chunkOffset);
	const u32* commands = reinterpret_cast<const u32*>(entry.storage + entry.commandOffset);
	bool cull = entry.cullable && sState.viewPlanesValid;
	MeshCuller culler;
	if (cull) {
		culler.initialise(sState.positionMatrices[entry.rigidMatrix]);
		// Reject the whole mesh before touching any GE state.
		u32 i = 0;
		while (i < entry.chunkCount && !culler.visible(chunks[i])) ++i;
		if (i == entry.chunkCount) { sTimings.culledVertices += entry.vertexCount; return true; }
	}
	const MeshChunk& lastChunk = chunks[entry.chunkCount - 1];
	reserveDisplayListMemory((lastChunk.wordOffset + lastChunk.wordCount) * sizeof(u32));
	const u8* vertices = entry.storage;
	if (mode == MeshUvCpu && !(vertices = refreshMeshUvs(entry))) return false;
	entry.gpuEpoch = sMeshCacheEpoch;
	loadMeshMatrices(entry);
	const LitProgram* lit = litMaterial();
	if (lit) applyLitMaterial(*lit, entry.format.colour);
	else if (!entry.format.colour) setGuMaterialColour(meshUniformColour());
	int projection = -1;
	if (mode != MeshUvRaw && mode != MeshUvCpu) {
		projection = mode == MeshUvMatrix ? GU_UV : mode == MeshUvPosition ? GU_POSITION : GU_NORMAL;
		if (mode == MeshUvNormal) for (u32 row = 0; row < 2; ++row) for (u32 column = 0; column < 3; ++column) matrix[row][column] *= entry.normalScale;
	}
	prepareSubmission(projection, matrix, lit);

	const u32 format = 0x12000000 | entry.format.guFormat();
	u32 submitted = 0;
	if (!REMOTE_FLAG(2)) {
		emitGuWords(&format, 1);
		for (u32 i = 0; i < entry.chunkCount; ++i) {
			const MeshChunk& chunk = chunks[i];
			if (cull && entry.chunkCount > 1 && !culler.visible(chunk)) { sTimings.culledVertices += chunk.vertexCount; continue; }
			submitted += chunk.vertexCount;
			if (vertices == entry.storage) { emitGuWords(commands + chunk.wordOffset, chunk.wordCount); continue; }
			const uintptr_t address = reinterpret_cast<uintptr_t>(vertices + chunk.vertexOffset);
			const u32 rebased[2] = {u32(0x10000000 | ((address >> 8) & 0x000f0000)), u32(0x01000000 | (address & 0x00ffffff))};
			emitGuWords(rebased, 2);
			emitGuWords(commands + chunk.wordOffset + 2, chunk.wordCount - 2);
		}
	}
	finishSubmission(submitted);
	const u32 drawn = submitted;
	if (projection == GU_POSITION) { ++sTimings.positionTexGenDraws; sTimings.positionTexGenVertices += drawn; }
	else if (projection == GU_UV) { ++sTimings.uvTexGenDraws; sTimings.uvTexGenVertices += drawn; }
	else if (projection == GU_NORMAL) { ++sTimings.normalTexGenDraws; sTimings.normalTexGenVertices += drawn; }
	sDebugBatchedPrimitives += entry.primitiveCount;
	return true;
}

bool drawMeshList(const u8* input, const u8* end, u32 timingWeight = 0)
{
	const u32 bytes = end - input;
	MeshTexGen mode = MeshUvRaw;
	Mtx matrix;
	u32 validationStart = timingWeight ? sceKernelGetSystemTimeLow() : 0;
	MeshCacheEntry* entry = findCachedMesh(input, bytes, mode, matrix);
	if (timingWeight) sTimings.meshCacheValidation += (u32)(sceKernelGetSystemTimeLow() - validationStart) * timingWeight;
	if (entry) {
		++sTimings.meshCacheHits;
		sTimings.cachedVertices += entry->vertexCount;
		return drawCachedMesh(*entry, mode, matrix);
	}
	MeshLayout layout;
	MeshScan scan;
	if (!liveMeshRevision() || !meshLayout(layout) || !scanMeshList(input, end, layout, scan)) return false;
	if (!scan.vertices) return true;
	entry = convertMesh(input, bytes, layout, scan, mode, matrix);
	return entry && drawCachedMesh(*entry, mode, matrix);
}
