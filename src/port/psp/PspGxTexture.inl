// GX texture conversion for the PSP GE. Included once by PspGxBackend.cpp,
// inside its anonymous namespace.
//
// Native formats are chosen to keep the source's precision in as few bytes as
// possible, because texel fetches share main RAM with both CPU threads:
//   CMPR         -> DXT1 (lossless; reduced images are filtered, re-encoded)
//   I4/I8/IA4    -> 8-bit indices into a constant table (exact)
//   RGB565       -> 5650, opaque RGB5A3 -> 5551 (exact)
//   IA8/RGBA8/translucent RGB5A3 -> 8888 when small, dithered 4444 when large
// The GE cannot sample above 512 texels and has no mirrored wrap, so larger
// images are box filtered and mirrored ones are stored unfolded. Shipped
// models contain almost no mipmaps; they are generated here.

const u32 kMaxTextureSize = 512;
const u32 kMaxTextureLevels = 8;
const u32 kTrueColourTexels = 128 * 256;

struct PspGxTexture {
	const void* source;
	u32 sourceHash;
	u16 sourceWidth, sourceHeight;
	u16 activeWidth, activeHeight; // Level 0 texels covered by one source tile.
	u16 storageWidth, storageHeight;
	GXTexFmt format;
	u8 nativeFormat, levels;
	u32 low; // Colour that replaces black texels, for lit materials.
	bool mirrorS, mirrorT;
	u8* pixels;
	u32 byteCount;
	u32 lastUse;
	u32 serial; // Distinguishes reuse of this slot from the bound texture.
	u64 gpuEpoch;
};

PspGxTexture sTextureCache[256];
u8 sTextureLookup[256];
PspGxTexture* sBoundTexture;
u32 sTextureCacheBytes;
u32 sTextureUseCounter;
u32 sTextureSerial;
// Framebuffer copies are refreshed continuously: no mipmaps for those.
const void* sCopyTargets[8];
u32 sCopyTargetCursor;
alignas(64) u32 sIntensityClut[256];
alignas(64) u32 sIntensityAlphaClut[256];

bool isCopyTarget(const void* source)
{
	for (const void* target : sCopyTargets) if (target == source) return true;
	return false;
}

u32 gxTextureBytes(u32 width, u32 height, GXTexFmt format)
{
	switch (format) {
	case GX_TF_I4: case GX_TF_CMPR: return ((width + 7) / 8) * ((height + 7) / 8) * 32;
	case GX_TF_I8: case GX_TF_IA4: return ((width + 7) / 8) * ((height + 3) / 4) * 32;
	case GX_TF_RGBA8: return ((width + 3) / 4) * ((height + 3) / 4) * 64;
	default: return ((width + 3) / 4) * ((height + 3) / 4) * 32;
	}
}

// Detects a new image loaded at a recycled address. Sampled sparsely; it only
// runs when the game initialises a texture object.
u32 textureHash(const void* source, u32 width, u32 height, GXTexFmt format)
{
	const u32 words = gxTextureBytes(width, height, format) / 4, step = MAX(1U, words / 64);
	const u32* data = static_cast<const u32*>(source);
	u32 hash = 2166136261U;
	for (u32 i = 0; i < words; i += step) hash = (hash ^ data[i]) * 16777619U;
	return hash;
}

bool textureSwizzled(u32 width, u32 height) { return width >= 8 && height >= 8; }

// Offset in a swizzled 16-bit image: 16-byte by eight-row blocks.
u32 texturePixelOffset(u32 x, u32 y, u32 width, u32 height)
{
	if (!textureSwizzled(width, height)) return y * width + x;
	return (y >> 3) * width * 8 + (x >> 3) * 64 + (y & 7) * 8 + (x & 7);
}

u32 nativeTexelBytes(u32 native)
{
	return native == GU_PSM_T8 ? 1 : native == GU_PSM_8888 ? 4 : 2;
}

// Every level is swizzled, so it occupies whole 16-byte by 8-row blocks.
u32 levelStrideBytes(u32 native, u32 width) { return MAX(16U, width * nativeTexelBytes(native)); }
u32 levelBytes(u32 native, u32 width, u32 height)
{
	if (native == GU_PSM_DXT1) return width * height / 2;
	return levelStrideBytes(native, width) * MAX(8U, height);
}

// ---- CMPR / DXT1 ----

// GE blocks store selectors first (low bits first), then little-endian
// endpoints. GX stores big-endian endpoints, then selectors high bits first.
const u8* gxCmprBlock(const u8* source, u32 width, u32 blockX, u32 blockY)
{
	return source + ((blockY / 2) * ((width + 7) / 8) + blockX / 2) * 32 + ((blockY & 1) * 2 + (blockX & 1)) * 8;
}

u8 reverseSelectors(u32 row)
{
	return ((row & 0xc0) >> 6) | ((row & 0x30) >> 2) | ((row & 0x0c) << 2) | ((row & 0x03) << 6);
}

void swapCmprBlock(const u8* source, u8* block)
{
	for (u32 row = 0; row < 4; ++row) block[row] = reverseSelectors(source[4 + row]);
	block[4] = source[1]; block[5] = source[0];
	block[6] = source[3]; block[7] = source[2];
}

void dxtPalette(const u8* block, u32 (&palette)[4])
{
	const u8 bigEndian[4] = {block[5], block[4], block[7], block[6]};
	decodeCmprPalette(bigEndian, palette);
}

void decodeDxtBlock(const u8* block, u32* out, u32 stride)
{
	u32 palette[4];
	dxtPalette(block, palette);
	for (u32 y = 0; y < 4; ++y) {
		u32 selectors = block[y];
		out[0] = palette[selectors & 3]; out[1] = palette[(selectors >> 2) & 3];
		out[2] = palette[(selectors >> 4) & 3]; out[3] = palette[selectors >> 6];
		out += stride;
	}
}

u32 packDxtEndpoint(s32 r, s32 g, s32 b)
{
	return ((r * 31 + 127) / 255) << 11 | ((g * 63 + 127) / 255) << 5 | ((b * 31 + 127) / 255);
}

// Range fit along the diagonal of the colour bounds. Alpha is one bit.
void encodeDxtBlock(const u32* colours, u8* block)
{
	s32 low[3] = {255, 255, 255}, high[3] = {0, 0, 0};
	u32 transparent = 0;
	for (u32 i = 0; i < 16; ++i) {
		const u32 c = colours[i];
		if (!(c >> 31)) { transparent |= 1U << i; continue; }
		const s32 r = c & 255, g = (c >> 8) & 255, b = (c >> 16) & 255;
		if (r < low[0]) low[0] = r; if (r > high[0]) high[0] = r;
		if (g < low[1]) low[1] = g; if (g > high[1]) high[1] = g;
		if (b < low[2]) low[2] = b; if (b > high[2]) high[2] = b;
	}
	if (transparent == 0xffff) { memset(block, 0xff, 4); memset(block + 4, 0, 4); return; }
	s32 redCovariance = 0, blueCovariance = 0;
	const s32 centre[3] = {(low[0] + high[0]) / 2, (low[1] + high[1]) / 2, (low[2] + high[2]) / 2};
	for (u32 i = 0; i < 16; ++i) {
		const u32 c = colours[i];
		if (!(c >> 31)) continue;
		const s32 g = s32((c >> 8) & 255) - centre[1];
		redCovariance += (s32(c & 255) - centre[0]) * g;
		blueCovariance += (s32((c >> 16) & 255) - centre[2]) * g;
	}
	for (u32 i = 0; i < 3; ++i) { const s32 inset = (high[i] - low[i]) >> 4; low[i] += inset; high[i] -= inset; }
	if (redCovariance < 0) { s32 t = low[0]; low[0] = high[0]; high[0] = t; }
	if (blueCovariance < 0) { s32 t = low[2]; low[2] = high[2]; high[2] = t; }
	u32 first = packDxtEndpoint(high[0], high[1], high[2]), second = packDxtEndpoint(low[0], low[1], low[2]);
	// The endpoint order selects four opaque colours or three plus transparent.
	if ((first < second) != (transparent != 0)) { u32 t = first; first = second; second = t; }
	block[4] = first; block[5] = first >> 8; block[6] = second; block[7] = second >> 8;
	const u32 a = decodeRgb565(first), b = decodeRgb565(second);
	const s32 base[3] = {s32(b & 255), s32((b >> 8) & 255), s32((b >> 16) & 255)};
	const s32 axis[3] = {s32(a & 255) - base[0], s32((a >> 8) & 255) - base[1], s32((a >> 16) & 255) - base[2]};
	const s32 length = axis[0] * axis[0] + axis[1] * axis[1] + axis[2] * axis[2];
	for (u32 y = 0; y < 4; ++y) {
		u32 selectors = 0;
		for (u32 x = 0; x < 4; ++x) {
			const u32 c = colours[y * 4 + x];
			const s32 t = (s32(c & 255) - base[0]) * axis[0] + (s32((c >> 8) & 255) - base[1]) * axis[1]
			    + (s32((c >> 16) & 255) - base[2]) * axis[2];
			u32 selector;
			if (transparent) selector = !(c >> 31) ? 3 : t * 4 > length * 3 ? 0 : t * 4 > length ? 2 : 1;
			else selector = length == 0 || t * 6 > length * 5 ? 0 : t * 2 > length ? 2 : t * 6 > length ? 3 : 1;
			selectors |= selector << (x * 2);
		}
		block[y] = selectors;
	}
}

// Mean of the opaque texels in a 1x1, 2x1, 1x2 or 2x2 footprint.
inline u32 averageTexels(const u32* texel, u32 stride, u32 stepX, u32 stepY)
{
	if (stepX == 2 && stepY == 2) {
		const u32 a = texel[0], b = texel[1], c = texel[stride], d = texel[stride + 1];
		if (a & b & c & d & 0x80000000) {
			const u32 redBlue = (a & 0xff00ff) + (b & 0xff00ff) + (c & 0xff00ff) + (d & 0xff00ff) + 0x20002;
			const u32 green = ((a >> 8) & 255) + ((b >> 8) & 255) + ((c >> 8) & 255) + ((d >> 8) & 255) + 2;
			return 0xff000000 | ((redBlue >> 2) & 0xff00ff) | ((green << 6) & 0xff00);
		}
	}
	u32 redBlue = 0, green = 0, count = 0;
	for (u32 y = 0; y < stepY; ++y) for (u32 x = 0; x < stepX; ++x) {
		const u32 c = texel[y * stride + x];
		if (!(c >> 31)) continue;
		redBlue += c & 0xff00ff; green += (c >> 8) & 255; ++count;
	}
	if (count * 2 < stepX * stepY) return 0;
	return 0xff000000 | (redBlue & 0xffff) / count | ((redBlue >> 16) / count) << 16 | (green / count) << 8;
}

// Build one DXT1 level by averaging stepX by stepY texels of either the GX
// source image or the previous GE level.
void reduceDxt(u8* output, u32 width, u32 height, u32 stride, const u8* source, u32 sourceWidth, bool gxSource,
               u32 stepX, u32 stepY)
{
	u32 texels[64], colours[16];
	for (u32 y = 0; y < height / 4; ++y) for (u32 x = 0; x < width / 4; ++x) {
		for (u32 j = 0; j < stepY; ++j) for (u32 i = 0; i < stepX; ++i) {
			const u32 blockX = x * stepX + i, blockY = y * stepY + j;
			u8 swapped[8];
			const u8* block = swapped;
			if (gxSource) swapCmprBlock(gxCmprBlock(source, sourceWidth, blockX, blockY), swapped);
			else block = source + (blockY * (sourceWidth / 4) + blockX) * 8;
			decodeDxtBlock(block, texels + j * 32 + i * 4, 8);
		}
		for (u32 j = 0; j < 4; ++j) for (u32 i = 0; i < 4; ++i)
			colours[j * 4 + i] = averageTexels(texels + j * stepY * 8 + i * stepX, 8, stepX, stepY);
		encodeDxtBlock(colours, output + (y * (stride / 4) + x) * 8);
	}
}

void fillDxtTexture(PspGxTexture& texture, u32 stepX, u32 stepY)
{
	const u8* source = static_cast<const u8*>(texture.source);
	const u32 columns = texture.activeWidth / 4, rows = texture.activeHeight / 4;
	const u32 storageColumns = texture.storageWidth / 4, storageRows = texture.storageHeight / 4;
	u8* pixels = texture.pixels;
	if (stepX == 1 && stepY == 1) {
		for (u32 y = 0; y < rows; ++y) for (u32 x = 0; x < columns; ++x)
			swapCmprBlock(gxCmprBlock(source, texture.sourceWidth, x, y), pixels + (y * storageColumns + x) * 8);
	} else {
		reduceDxt(pixels, texture.activeWidth, texture.activeHeight, texture.storageWidth, source, texture.sourceWidth,
		          true, stepX, stepY);
	}
	// Unfold mirrored tiles, or repeat the last block into unused storage.
	for (u32 y = 0; y < rows; ++y) for (u32 x = columns; x < storageColumns; ++x) {
		u8* block = pixels + (y * storageColumns + x) * 8;
		memcpy(block, pixels + (y * storageColumns + (texture.mirrorS ? 2 * columns - 1 - x : columns - 1)) * 8, 8);
		if (texture.mirrorS) for (u32 row = 0; row < 4; ++row) block[row] = reverseSelectors(block[row]);
	}
	for (u32 y = rows; y < storageRows; ++y) {
		u8* line = pixels + y * storageColumns * 8;
		memcpy(line, pixels + (texture.mirrorT ? 2 * rows - 1 - y : rows - 1) * storageColumns * 8, storageColumns * 8);
		if (texture.mirrorT) for (u32 x = 0; x < storageColumns; ++x) {
			u8* block = line + x * 8;
			u8 t = block[0]; block[0] = block[3]; block[3] = t;
			t = block[1]; block[1] = block[2]; block[2] = t;
		}
	}
	u32 width = texture.storageWidth, height = texture.storageHeight;
	for (u32 level = 1; level < texture.levels; ++level) {
		u8* next = pixels + levelBytes(GU_PSM_DXT1, width, height);
		reduceDxt(next, width / 2, height / 2, width / 2, pixels, width, false, 2, 2);
		pixels = next; width /= 2; height /= 2;
	}
}

// ---- Uncompressed formats ----

u16 ditheredTo4444(u32 colour, u32 x, u32 y)
{
	static const u8 bayer[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};
	const u32 bias = bayer[(y & 3) * 4 + (x & 3)]; // 0..15 sixteenths of a step.
	u32 result = 0;
	for (u32 i = 0; i < 3; ++i) result |= ((((colour >> (i * 8)) & 255) * 15 * 16 + bias * 255 + 127) / (255 * 16)) << (i * 4);
	return result | ((colour >> 24) * 15 + 127) / 255 << 12;
}

u16 readGx16(const u8* source) { return (u16)source[0] << 8 | source[1]; }

u32 decodeRgb5A3(u16 packed)
{
	if (packed & 0x8000)
		return GU_RGBA(expand5((packed >> 10) & 31), expand5((packed >> 5) & 31), expand5(packed & 31), 255);
	return GU_RGBA(expand4((packed >> 8) & 15), expand4((packed >> 4) & 15), expand4(packed & 15), expand3((packed >> 12) & 7));
}

// Untile level 0 into a linear image of native texels.
void decodeTexture(u8* output, u32 stride, const PspGxTexture& texture)
{
	const u8* tile = static_cast<const u8*>(texture.source);
	const u32 width = texture.sourceWidth, height = texture.sourceHeight, native = texture.nativeFormat;
	u32 tileWidth = 4, tileHeight = 4, tileBytes = 32;
	if (texture.format == GX_TF_I4 || texture.format == GX_TF_CMPR) tileWidth = tileHeight = 8;
	else if (texture.format == GX_TF_I8 || texture.format == GX_TF_IA4) tileWidth = 8;
	else if (texture.format == GX_TF_RGBA8) tileBytes = 64;
	for (u32 tileY = 0; tileY < height; tileY += tileHeight) for (u32 tileX = 0; tileX < width; tileX += tileWidth, tile += tileBytes) {
		const u32 columns = MIN(tileWidth, width - tileX), rows = MIN(tileHeight, height - tileY);
		for (u32 y = 0; y < rows; ++y) {
			u8* line = output + (tileY + y) * stride + tileX * nativeTexelBytes(native);
			switch (texture.format) {
			case GX_TF_I4:
				for (u32 x = 0; x < columns; ++x) line[x] = expand4((tile[y * 4 + x / 2] >> (x & 1 ? 0 : 4)) & 15);
				break;
			case GX_TF_I8: case GX_TF_IA4:
				for (u32 x = 0; x < columns; ++x) line[x] = tile[y * 8 + x];
				break;
			case GX_TF_RGB565:
				for (u32 x = 0; x < columns; ++x) {
					const u32 c = readGx16(tile + (y * 4 + x) * 2);
					reinterpret_cast<u16*>(line)[x] = (c >> 11) | (c & 0x07e0) | ((c & 31) << 11);
				}
				break;
			default:
				for (u32 x = 0; x < columns; ++x) {
					const u8* texel = tile + (y * 4 + x) * 2;
					u32 colour;
					if (texture.format == GX_TF_IA8) colour = texel[1] * 0x010101U | (u32)texel[0] << 24;
					else if (texture.format == GX_TF_RGB5A3) colour = decodeRgb5A3(readGx16(texel));
					else if (texture.format == GX_TF_RGBA8) colour = GU_RGBA(texel[1], texel[32], texel[33], texel[0]);
					else colour = decodeTexturePixel(static_cast<const u8*>(texture.source), width, texture.format, tileX + x, tileY + y);
					if (native == GU_PSM_8888) reinterpret_cast<u32*>(line)[x] = colour;
					else if (native == GU_PSM_5551) reinterpret_cast<u16*>(line)[x] = ((colour >> 3) & 31) | ((colour >> 6) & 0x3e0) | ((colour >> 9) & 0x7c00) | 0x8000;
					else reinterpret_cast<u16*>(line)[x] = ditheredTo4444(colour, tileX + x, tileY + y);
				}
			}
		}
	}
}

// Halve a linear image in place on either axis, rounding to nearest.
void reduceLinear(u8* pixels, u32 stride, u32 width, u32 height, const PspGxTexture& texture, u32 stepX, u32 stepY)
{
	const u32 native = texture.nativeFormat;
	const u32 count = stepX * stepY, shift = count == 4 ? 2 : count == 2 ? 1 : 0, half = count >> 1;
	for (u32 y = 0; y < height / stepY; ++y) {
		const u8* source = pixels + y * stepY * stride;
		u8* output = pixels + y * stride;
		for (u32 x = 0; x < width / stepX; ++x) {
			u32 low = 0, high = 0; // Widely spaced fields leave room for four addends.
			for (u32 j = 0; j < stepY; ++j) for (u32 i = 0; i < stepX; ++i) {
				const u8* texel = source + j * stride + (x * stepX + i) * nativeTexelBytes(native);
				if (native == GU_PSM_T8) { low += texture.format == GX_TF_IA4 ? (*texel & 15) | (*texel & 0xf0) << 16 : *texel; continue; }
				if (native == GU_PSM_8888) {
					const u32 c = *reinterpret_cast<const u32*>(texel);
					low += c & 0x00ff00ff; high += (c >> 8) & 0x00ff00ff; continue;
				}
				const u32 c = *reinterpret_cast<const u16*>(texel);
				if (native == GU_PSM_4444) low += (c & 0x0f0f) | ((c << 12) & 0x0f0f0000);
				else if (native == GU_PSM_5650) low += (c & 0xf81f) | ((c & 0x07e0) << 16);
				else low += (c & 0x7c1f) | ((c & 0x03e0) << 16);
			}
			if (native == GU_PSM_T8) {
				if (texture.format == GX_TF_IA4) output[x] = (((low & 0xffff) + half) >> shift) | (((low >> 16) + half * 16) >> shift & 0xf0);
				else output[x] = (low + half) >> shift;
			} else if (native == GU_PSM_8888) {
				const u32 round = half * 0x10001;
				reinterpret_cast<u32*>(output)[x] = (((low + round) >> shift) & 0x00ff00ff) | ((((high + round) >> shift) & 0x00ff00ff) << 8);
			} else if (native == GU_PSM_4444) {
				low = ((low + half * 0x01010101U) >> shift) & 0x0f0f0f0f;
				reinterpret_cast<u16*>(output)[x] = low | low >> 12;
			} else if (native == GU_PSM_5650) {
				low = ((low + half * 0x00200801U) >> shift) & 0x07e0f81f;
				reinterpret_cast<u16*>(output)[x] = low | low >> 16;
			} else {
				low = ((low + half * 0x00200401U) >> shift) & 0x03e07c1f;
				reinterpret_cast<u16*>(output)[x] = low | low >> 16 | 0x8000;
			}
		}
	}
}

void swizzleLevel(u8* output, const u8* pixels, u32 sourceStride, u32 native, u32 width, u32 height)
{
	const u32 rowBytes = width * nativeTexelBytes(native), stride = levelStrideBytes(native, width);
	for (u32 y = 0; y < height; y += 8) for (u32 x = 0; x < stride; x += 16) {
		const u32 bytes = MIN(16U, rowBytes - x);
		for (u32 row = 0; row < 8; ++row, output += 16) {
			const u8* line = pixels + MIN(y + row, height - 1) * sourceStride + x;
			if (bytes == 16) {
				const u32* from = reinterpret_cast<const u32*>(line); u32* to = reinterpret_cast<u32*>(output);
				to[0] = from[0]; to[1] = from[1]; to[2] = from[2]; to[3] = from[3];
			} else memcpy(output, line, bytes);
		}
	}
}

void fillLinearTexture(PspGxTexture& texture, u32 stepX, u32 stepY, u8* scratch, u32 stride)
{
	const u32 native = texture.nativeFormat, bytes = nativeTexelBytes(native);
	decodeTexture(scratch, stride, texture);
	if (stepX * stepY > 1) reduceLinear(scratch, stride, texture.sourceWidth, texture.sourceHeight, texture, stepX, stepY);
	const u32 width = texture.activeWidth, height = texture.activeHeight;
	for (u32 y = 0; y < height; ++y) for (u32 x = width; x < texture.storageWidth; ++x)
		memcpy(scratch + y * stride + x * bytes, scratch + y * stride + (texture.mirrorS ? 2 * width - 1 - x : width - 1) * bytes, bytes);
	for (u32 y = height; y < texture.storageHeight; ++y)
		memcpy(scratch + y * stride, scratch + (texture.mirrorT ? 2 * height - 1 - y : height - 1) * stride, texture.storageWidth * bytes);
	u8* output = texture.pixels;
	u32 levelWidth = texture.storageWidth, levelHeight = texture.storageHeight;
	for (u32 level = 0; ; ++level) {
		swizzleLevel(output, scratch, stride, native, levelWidth, levelHeight);
		if (level + 1 == texture.levels) break;
		output += levelBytes(native, levelWidth, levelHeight);
		reduceLinear(scratch, stride, levelWidth, levelHeight, texture, 2, 2);
		levelWidth /= 2; levelHeight /= 2;
	}
}

// ---- Cache ----

void textureCacheUsage(u32& count, u32& bytes)
{
	count = 0; bytes = sTextureCacheBytes;
	for (const PspGxTexture& texture : sTextureCache) if (texture.pixels) ++count;
}

void releaseTexture(PspGxTexture& texture)
{
	if (sBoundTexture == &texture) sBoundTexture = nullptr;
	if (texture.pixels) {
		free(texture.pixels);
		sTextureCacheBytes -= texture.byteCount;
	}
	memset(&texture, 0, sizeof(texture));
}

PspGxTexture* oldestResidentTexture()
{
	PspGxTexture* result = nullptr;
	for (u32 i = 0; i < ARRAY_SIZE(sTextureCache); ++i) {
		if (!sTextureCache[i].pixels) continue;
		if (sTextureCache[i].gpuEpoch == sMeshCacheEpoch) continue;
		if (!result || sTextureCache[i].lastUse < result->lastUse) result = &sTextureCache[i];
	}
	return result;
}

PspGxTexture* leastRecentlyUsedTexture()
{
	for (u32 i = 0; i < ARRAY_SIZE(sTextureCache); ++i) if (!sTextureCache[i].pixels) return &sTextureCache[i];
	return oldestResidentTexture();
}

// Finish only when texture pressure leaves no safe victim. Already queued
// draws must complete before their texels can be freed/reused. GU state and
// the current render target persist when the direct list is restarted.
bool finishTextureUses()
{
	if (!sState.listOpen) return false;
	u32 start = sceKernelGetSystemTimeLow();
	finishGuList(); sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);
	meshCacheGpuIdle();
	sTimings.listWait += (u32)(sceKernelGetSystemTimeLow() - start);
	++sTimings.splits; ++sTimings.textureSyncs;
	sceGuStart(GU_DIRECT, sGxDisplayList);
	return true;
}

bool reclaimStaleMeshesForTexture(u32 bytes);

u8* allocateTexturePixels(u32 byteCount)
{
	if (byteCount > kTextureCacheLimit) return nullptr;
	while (sTextureCacheBytes + byteCount > kTextureCacheLimit) {
		PspGxTexture* victim = oldestResidentTexture();
		if (!victim && finishTextureUses()) victim = oldestResidentTexture();
		if (!victim) return nullptr;
		releaseTexture(*victim);
	}
	// The game heap can run out before this cache reaches its own budget.
	// Release old scene resources and retry, while preserving queued GE reads.
	for (;;) {
		if (void* pixels = memalign(64, byteCount)) return static_cast<u8*>(pixels);
		if (reclaimStaleMeshesForTexture(byteCount)) if (void* pixels = memalign(64, byteCount)) return static_cast<u8*>(pixels);
		PspGxTexture* victim = oldestResidentTexture();
		if (!victim && finishTextureUses()) victim = oldestResidentTexture();
		if (!victim) return nullptr;
		releaseTexture(*victim); ++sTimings.textureMemoryEvictions;
	}
}

u32 textureReduction(u32 size, bool unfold)
{
	u32 step = 1;
	while ((size + step - 1) / step * (unfold ? 2 : 1) > kMaxTextureSize) step <<= 1;
	return step;
}

u32 chooseNativeFormat(const void* source, u32 width, u32 height, GXTexFmt format)
{
	switch (format) {
	case GX_TF_I4: case GX_TF_I8: case GX_TF_IA4: return GU_PSM_T8;
	case GX_TF_RGB565: return GU_PSM_5650;
	case GX_TF_CMPR:
		if (width >= 8 && height >= 8 && !(width & 3) && !(height & 3)) return GU_PSM_DXT1;
		break;
	case GX_TF_RGB5A3: {
		const u8* texels = static_cast<const u8*>(source);
		const u32 bytes = gxTextureBytes(width, height, format);
		u32 opaque = 0x80;
		for (u32 i = 0; i < bytes; i += 2) opaque &= texels[i];
		if (opaque) return GU_PSM_5551;
		break;
	}
	default: break;
	}
	return width * height <= kTrueColourTexels ? GU_PSM_8888 : GU_PSM_4444;
}

// texel' = low + (1 - low) * texel, on every stored level.
void raiseTextureBlack(PspGxTexture& texture)
{
	u8 table[3][256];
	for (u32 c = 0; c < 3; ++c) {
		const u32 low = (texture.low >> (c * 8)) & 255;
		for (u32 i = 0; i < 256; ++i) table[c][i] = low + ((255 - low) * i + 127) / 255;
	}
	if (texture.nativeFormat == GU_PSM_8888) {
		u32* texels = reinterpret_cast<u32*>(texture.pixels);
		for (u32 i = 0; i < texture.byteCount / 4; ++i) {
			const u32 c = texels[i];
			texels[i] = (c & 0xff000000) | table[0][c & 255] | table[1][(c >> 8) & 255] << 8 | table[2][(c >> 16) & 255] << 16;
		}
	} else if (texture.nativeFormat == GU_PSM_4444) {
		u16* texels = reinterpret_cast<u16*>(texture.pixels);
		for (u32 i = 0; i < texture.byteCount / 2; ++i) {
			const u32 c = texels[i];
			texels[i] = (c & 0xf000) | table[0][(c & 15) * 17] / 17 | table[1][((c >> 4) & 15) * 17] / 17 << 4 | table[2][((c >> 8) & 15) * 17] / 17 << 8;
		}
	} else for (u32 i = 0; i < texture.byteCount; i += 8) {
		u8* block = texture.pixels + i;
		u32 ends[2], raised[2];
		for (u32 j = 0; j < 2; ++j) {
			ends[j] = block[4 + j * 2] | block[5 + j * 2] << 8;
			raised[j] = (table[0][expand5(ends[j] >> 11)] >> 3) << 11 | (table[1][((ends[j] >> 5) & 63) * 255 / 63] >> 2) << 5 | table[2][expand5(ends[j] & 31)] >> 3;
		}
		// The order of the endpoints selects the block's palette mode.
		const bool opaque = ends[0] > ends[1];
		if (raised[0] == raised[1]) {
			if (opaque) memset(block, 0, 4);
		} else if ((raised[0] > raised[1]) != opaque) {
			const u32 swap = raised[0]; raised[0] = raised[1]; raised[1] = swap;
			for (u32 row = 0; row < 4; ++row) block[row] ^= opaque ? 0x55 : 0x55 & ~(block[row] >> 1);
		}
		for (u32 j = 0; j < 2; ++j) { block[4 + j * 2] = raised[j]; block[5 + j * 2] = raised[j] >> 8; }
	}
}

// Convert the source into this texture's existing storage.
bool fillTexture(PspGxTexture& texture)
{
	const u32 stepX = textureReduction(texture.sourceWidth, texture.mirrorS), stepY = textureReduction(texture.sourceHeight, texture.mirrorT);
	if (texture.nativeFormat == GU_PSM_DXT1) {
		fillDxtTexture(texture, stepX, stepY);
		++sTimings.compressedTextureUploads;
	} else {
		// The transient vertex arena doubles as a linear staging image.
		const u32 stride = (MAX((u32)texture.sourceWidth, (u32)texture.storageWidth) * nativeTexelBytes(texture.nativeFormat) + 15) & ~15;
		const u32 bytes = stride * MAX((u32)texture.sourceHeight, (u32)texture.storageHeight);
		if (bytes > sizeof(sTransientVertices)) return false;
		const u32 begin = (sTransientUsed + 63) & ~63U;
		u8* scratch = sTransientVertices + begin;
		if (begin + bytes > sizeof(sTransientVertices)) {
			// Nothing may still read vertices that staging would overwrite.
			if (!finishTextureUses()) return false;
			scratch = sTransientVertices;
		}
		fillLinearTexture(texture, stepX, stepY, scratch, stride);
		sTimings.textureDecodedPixels += (u32)texture.sourceWidth * texture.sourceHeight;
	}
	if (texture.low) raiseTextureBlack(texture);
	sceKernelDcacheWritebackRange(texture.pixels, texture.byteCount);
	return true;
}

PspGxTexture* convertTexture(const void* source, u16 width, u16 height, GXTexFmt format, bool mirrorS = false, bool mirrorT = false,
                              u32 low = 0)
{
	if (!source || !width || !height) return nullptr;
	mirrorS = mirrorS && !(width & (width - 1)); mirrorT = mirrorT && !(height & (height - 1));
	const auto matches = [&](const PspGxTexture& texture) {
		return texture.source == source && texture.pixels && texture.sourceWidth == width && texture.sourceHeight == height
		    && texture.format == format && texture.mirrorS == mirrorS && texture.mirrorT == mirrorT && texture.low == low;
	};
	const u32 address = reinterpret_cast<uintptr_t>(source) >> 5;
	u8& guess = sTextureLookup[(address ^ (address >> 8) ^ (address >> 16)) & 255];
	if (matches(sTextureCache[guess])) {
		sTextureCache[guess].lastUse = ++sTextureUseCounter;
		return &sTextureCache[guess];
	}
	for (u32 i = 0; i < ARRAY_SIZE(sTextureCache); ++i) if (matches(sTextureCache[i])) {
		guess = i;
		sTextureCache[i].lastUse = ++sTextureUseCounter;
		return &sTextureCache[i];
	}

	if (low) {
		// Animated constants must not fill the cache: settle for the closest
		// of the copies that already exist.
		PspGxTexture* closest = nullptr;
		u32 copies = 0, distance = ~0U;
		for (PspGxTexture& texture : sTextureCache) {
			if (!texture.pixels || texture.source != source || !texture.low || texture.mirrorS != mirrorS || texture.mirrorT != mirrorT) continue;
			++copies;
			u32 difference = 0;
			for (u32 c = 0; c < 24; c += 8) difference += abs(s32((texture.low >> c) & 255) - s32((low >> c) & 255));
			if (difference < distance) { distance = difference; closest = &texture; }
		}
		if (copies >= 4 && closest) { closest->lastUse = ++sTextureUseCounter; return closest; }
	}
	++sTimings.textureMisses;
	PspGxTexture next;
	memset(&next, 0, sizeof(next));
	next.source = source; next.sourceWidth = width; next.sourceHeight = height; next.format = format;
	next.mirrorS = mirrorS; next.mirrorT = mirrorT;
	next.low = low;
	next.nativeFormat = chooseNativeFormat(source, width, height, format);
	if (low && next.nativeFormat != GU_PSM_DXT1) next.nativeFormat = width * height <= kTrueColourTexels ? GU_PSM_8888 : GU_PSM_4444;
	const u32 stepX = textureReduction(width, mirrorS), stepY = textureReduction(height, mirrorT);
	next.activeWidth = (width + stepX - 1) / stepX; next.activeHeight = (height + stepY - 1) / stepY;
	next.storageWidth = nextPowerOfTwo(next.activeWidth * (mirrorS ? 2 : 1));
	next.storageHeight = nextPowerOfTwo(next.activeHeight * (mirrorT ? 2 : 1));
	if (next.nativeFormat == GU_PSM_DXT1 && ((next.activeWidth | next.activeHeight) & 3)) next.nativeFormat = GU_PSM_4444;
	next.levels = 1;
	u32 levelWidth = next.storageWidth, levelHeight = next.storageHeight;
	next.byteCount = levelBytes(next.nativeFormat, levelWidth, levelHeight);
	// Images padded to a power of two are interface art: no repeat, no mipmaps.
	const bool padded = next.storageWidth != next.activeWidth * (mirrorS ? 2 : 1) || next.storageHeight != next.activeHeight * (mirrorT ? 2 : 1);
	if (!padded && !isCopyTarget(source)) while (next.levels < kMaxTextureLevels && levelWidth >= 16 && levelHeight >= 16) {
		levelWidth /= 2; levelHeight /= 2;
		next.byteCount += levelBytes(next.nativeFormat, levelWidth, levelHeight);
		++next.levels;
	}
	next.pixels = allocateTexturePixels(next.byteCount);
	if (!next.pixels) return nullptr;
	PspGxTexture* texture = leastRecentlyUsedTexture();
	if (!texture && finishTextureUses()) texture = leastRecentlyUsedTexture();
	if (!texture || !fillTexture(next)) { free(next.pixels); return nullptr; }
	if (texture->pixels) releaseTexture(*texture);
	next.sourceHash = textureHash(source, width, height, format);
	next.lastUse = ++sTextureUseCounter;
	next.serial = ++sTextureSerial;
	sTextureCacheBytes += next.byteCount;
	*texture = next;
	guess = texture - sTextureCache;
	return texture;
}

// The game reuses heap addresses between areas. Drop conversions whose source
// now holds another image.
void verifyTextureSource(const void* source)
{
	for (PspGxTexture& texture : sTextureCache) {
		if (!texture.pixels || texture.source != source || isCopyTarget(source)) continue;
		if (textureHash(source, texture.sourceWidth, texture.sourceHeight, texture.format) == texture.sourceHash) continue;
		texture.source = nullptr; // Keep the texels for queued draws; eviction frees them.
	}
}

void refreshCopiedTexture(const void* source, GXTexFmt format)
{
	if (!isCopyTarget(source)) {
		sCopyTargets[sCopyTargetCursor] = source;
		sCopyTargetCursor = (sCopyTargetCursor + 1) % ARRAY_SIZE(sCopyTargets);
	}
	for (PspGxTexture& texture : sTextureCache)
		if (texture.source == source && texture.pixels && texture.format == format) fillTexture(texture);
}

void bindClut(u32 format)
{
	if (!sIntensityClut[255]) {
		for (u32 i = 0; i < 256; ++i) {
			sIntensityClut[i] = i * 0x01010101U;
			sIntensityAlphaClut[i] = (i & 15) * 0x00111111U | (i >> 4) * 0x11000000U;
		}
		sceKernelDcacheWritebackRange(sIntensityClut, sizeof(sIntensityClut));
		sceKernelDcacheWritebackRange(sIntensityAlphaClut, sizeof(sIntensityAlphaClut));
	}
	const u32 values[] = {u32(format == GX_TF_IA4)};
	if (!guValuesChanged(sState.raster.clut, values, 4096)) return;
	sceGuClutMode(GU_PSM_8888, 0, 255, 0);
	sceGuClutLoad(32, values[0] ? sIntensityAlphaClut : sIntensityClut);
}

void bindTexture(const PspGxTexture& texture, bool linear, u32 wrapS, u32 wrapT)
{
	if (texture.nativeFormat == GU_PSM_T8) bindClut(texture.format);
	const u32 values[] = {texture.serial, u32(linear), wrapS, wrapT};
	if (!guValuesChanged(sState.raster.texture, values, 2048)) return;
	const u32 native = texture.nativeFormat;
	sceGuTexMode(native, texture.levels - 1, 0, native != GU_PSM_DXT1);
	const u8* pixels = texture.pixels;
	u32 width = texture.storageWidth, height = texture.storageHeight;
	for (u32 level = 0; level < texture.levels; ++level) {
		sceGuTexImage(level, width, height, native == GU_PSM_DXT1 ? width : levelStrideBytes(native, width) / nativeTexelBytes(native), pixels);
		pixels += levelBytes(native, width, height);
		width /= 2; height /= 2;
	}
	sceGuTexFilter(!linear ? GU_NEAREST : texture.levels > 1 ? GU_LINEAR_MIPMAP_NEAREST : GU_LINEAR, linear ? GU_LINEAR : GU_NEAREST);
	sceGuTexWrap(wrapS == GX_CLAMP ? GU_CLAMP : GU_REPEAT, wrapT == GX_CLAMP ? GU_CLAMP : GU_REPEAT);
	sceGuTexScale((f32)texture.activeWidth / texture.storageWidth, (f32)texture.activeHeight / texture.storageHeight);
	sceGuTexOffset(0.0f, 0.0f);
}
