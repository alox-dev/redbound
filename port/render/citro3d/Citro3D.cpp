#include "Citro3D.h"
#include "ImageLoader.h"
#include "TextureTiling.h"
#include <math/float4.h>
#include <3ds.h>
#include <algorithm>
#include <cmath>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "scene_shbin.h"

USING_NAMESPACE(lang)
USING_NAMESPACE(math)
USING_NAMESPACE(redbound)

BEGIN_NAMESPACE(gr)

bool citro3dShuttingDown = false;

static bool fileExists(const std::string& p) {
	struct stat st;
	return stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

static std::string baseName(const std::string& p) {
	const size_t i = p.find_last_of("/\\");
	return i == std::string::npos ? p : p.substr(i + 1);
}

static GPU_TESTFUNC depthFunc(redbound::CompareFunc f, bool inverted) {
	switch (f) {
	case CompareFunc::Never: return GPU_NEVER;
	case CompareFunc::Always: return GPU_ALWAYS;
	case CompareFunc::Equal: return GPU_EQUAL;
	case CompareFunc::NotEqual: return GPU_NOTEQUAL;
	case CompareFunc::Less: return inverted ? GPU_GREATER : GPU_LESS;
	case CompareFunc::LessEqual: return inverted ? GPU_GEQUAL : GPU_LEQUAL;
	case CompareFunc::Greater: return inverted ? GPU_LESS : GPU_GREATER;
	default: return inverted ? GPU_LEQUAL : GPU_GEQUAL;
	}
}

static GPU_BLENDFACTOR blendFactor(redbound::BlendFactor f) {
	switch (f) {
	case BlendFactor::Zero: return GPU_ZERO;
	case BlendFactor::SrcColor: return GPU_SRC_COLOR;
	case BlendFactor::OneMinusSrcColor: return GPU_ONE_MINUS_SRC_COLOR;
	case BlendFactor::DstColor: return GPU_DST_COLOR;
	case BlendFactor::OneMinusDstColor: return GPU_ONE_MINUS_DST_COLOR;
	case BlendFactor::SrcAlpha: return GPU_SRC_ALPHA;
	case BlendFactor::OneMinusSrcAlpha: return GPU_ONE_MINUS_SRC_ALPHA;
	case BlendFactor::DstAlpha: return GPU_DST_ALPHA;
	case BlendFactor::OneMinusDstAlpha: return GPU_ONE_MINUS_DST_ALPHA;
	case BlendFactor::SrcAlphaSaturate: return GPU_SRC_ALPHA_SATURATE;
	default: return GPU_ONE;
	}
}

static GPU_BLENDEQUATION blendEquation(redbound::BlendEquation e) {
	switch (e) {
	case BlendEquation::Subtract: return GPU_BLEND_SUBTRACT;
	case BlendEquation::ReverseSubtract: return GPU_BLEND_REVERSE_SUBTRACT;
	default: return GPU_BLEND_ADD;
	}
}

bool Citro3D_Effect::unlit() const {
	return !lit;
}

bool Citro3D_Effect::isWater() const {
	if (findTechnique("Water") >= 0) return true;
	const std::string b = baseName(name);
	return b.compare(0, 5, "water") == 0;
}

int Citro3D_Effect::findTechnique(const std::string& n) const {
	for (size_t i = 0; i < techniqueNames.size(); ++i)
		if (techniqueNames[i] == n) return (int)i;
	return -1;
}


namespace {

const uint32_t TEXTURE_CACHE_MAGIC = 0x52425432;

struct TextureCacheHeader {
	uint32_t magic;
	uint16_t width, height;
	uint8_t format, levels;
	uint16_t padding;
	uint32_t bytes;
};

std::string cacheFile(const std::string& dir, const std::string& source, int maxSize) {
	if (dir.empty()) return std::string();
	std::string name = baseName(source);
	for (char& c : name)
		if (!isalnum((unsigned char)c) && c != '.' && c != '_' && c != '-') c = '_';
	char suffix[32];
	snprintf(suffix, sizeof(suffix), ".%d.rbt", maxSize);
	return dir + "/" + name + suffix;
}

}

Citro3D_Texture::Citro3D_Texture(Citro3D_Context* ctx, const String& filename) :
	m_owner(ctx), m_name(baseName(filename.c_str())), m_width(1), m_height(1), m_valid(false), m_renderTarget(false), m_alpha(false), m_meanRed(-1.f), m_bytes(0)
{
	if (m_owner) m_owner->registerTexture(this);
	const u64 started = svcGetSystemTick();
	struct TickGuard {
		Citro3D_Context* ctx;
		u64 started;
		~TickGuard() { ctx->textureTicks += svcGetSystemTick() - started; }
	} guard{ ctx, started };
	const std::string path = filename.c_str();
	const std::string cache = cacheFile(ctx->cacheDir(), path, ctx->maxTextureSize());
	if (!cache.empty() && loadFromCache(ctx, cache)) {
		++ctx->texturesLoaded;
		++ctx->texturesCached;
		return;
	}
	redbound::Image img;
	if (!redbound::loadImage(path, img) || img.levels.empty()) {
		printf("[citro3d] texture '%s': %s\n", path.c_str(), img.error.c_str());
		createChecker();
		++ctx->texturesFailed;
		return;
	}

	const int maxSize = ctx->maxTextureSize();
	RgbaLevel base;
	base.width = picaTextureSize(img.levels[0].width, maxSize);
	base.height = picaTextureSize(img.levels[0].height, maxSize);
	if (base.width == img.levels[0].width && base.height == img.levels[0].height) {
		base.rgba.swap(img.levels[0].rgba);
	} else {
		base = resampleRgba(&img.levels[0].rgba[0], img.levels[0].width, img.levels[0].height, base.width, base.height);
	}
	if (ctx->flipTextures) {
		const size_t row = (size_t)base.width * 4;
		std::vector<uint8_t> tmp(row);
		for (int y = 0; y < base.height / 2; ++y) {
			uint8_t* a = &base.rgba[(size_t)y * row];
			uint8_t* b = &base.rgba[(size_t)(base.height - 1 - y) * row];
			memcpy(&tmp[0], a, row);
			memcpy(a, b, row);
			memcpy(b, &tmp[0], row);
		}
	}

	char note[256];
	snprintf(note, sizeof(note), "tex %s %dx%d -> %dx%d %s levels %d flip %d", baseName(path).c_str(),
	         img.levels[0].width, img.levels[0].height, base.width, base.height,
	         img.hasAlpha ? "rgba8" : "rgb565", picaMipLevels(base.width, base.height), (int)img.verticalFlipFlag);
	ctx->report(note);
	const TexelFormat format = chooseTexelFormat(img.hasAlpha);
	m_alpha = format == TexelFormat::RGBA8;
	const GPU_TEXCOLOR gpuFormat = format == TexelFormat::RGBA8 ? GPU_RGBA8 : GPU_RGB565;
	const int levels = picaMipLevels(base.width, base.height);
	if (!C3D_TexInitMipmap(&m_tex, (u16)base.width, (u16)base.height, gpuFormat)) {
		printf("[citro3d] out of texture memory for '%s' (%dx%d)\n", path.c_str(), base.width, base.height);
		createChecker();
		++ctx->texturesFailed;
		return;
	}
	m_width = base.width;
	m_height = base.height;
	m_valid = true;
	m_bytes = texelBytes(format) * (size_t)base.width * base.height * 4 / 3;
	ctx->textureBytes += m_bytes;

	RgbaLevel level = base;
	std::vector<uint8_t> tiled;
	for (int l = 0; l < levels; ++l) {
		if (l > 0) level = halveRgba(level);
		tiled.resize(texelBytes(format) * (size_t)level.width * level.height);
		tileLevel(&level.rgba[0], level.width, level.height, format, &tiled[0]);
		u32 size = 0;
		void* dst = C3D_Tex2DGetImagePtr(&m_tex, l, &size);
		if (!dst || size < tiled.size()) break;
		memcpy(dst, &tiled[0], tiled.size());
	}
	applyFilters();
	C3D_TexFlush(&m_tex);
	if (!cache.empty()) saveToCache(cache, format, levels);
	++ctx->texturesLoaded;
}

void Citro3D_Texture::applyFilters() {
	C3D_TexSetFilter(&m_tex, GPU_LINEAR, GPU_LINEAR);
	C3D_TexSetFilterMipmap(&m_tex, GPU_LINEAR);
	C3D_TexSetWrap(&m_tex, GPU_REPEAT, GPU_REPEAT);
}

bool Citro3D_Texture::loadFromCache(Citro3D_Context* ctx, const std::string& path) {
	FILE* f = fopen(path.c_str(), "rb");
	if (!f) return false;
	TextureCacheHeader header;
	if (fread(&header, sizeof(header), 1, f) != 1 || header.magic != TEXTURE_CACHE_MAGIC) {
		fclose(f);
		return false;
	}
	const GPU_TEXCOLOR gpuFormat = header.format == (uint8_t)TexelFormat::RGBA8 ? GPU_RGBA8 : GPU_RGB565;
	if (!C3D_TexInitMipmap(&m_tex, header.width, header.height, gpuFormat)) {
		fclose(f);
		return false;
	}
	u32 size = 0;
	void* dst = C3D_Tex2DGetImagePtr(&m_tex, -1, &size);
	if (!dst || size < header.bytes || fread(dst, 1, header.bytes, f) != header.bytes) {
		C3D_TexDelete(&m_tex);
		fclose(f);
		return false;
	}
	fclose(f);
	m_width = header.width;
	m_height = header.height;
	m_valid = true;
	m_alpha = header.format == (uint8_t)TexelFormat::RGBA8;
	m_bytes = header.bytes;
	ctx->textureBytes += m_bytes;
	applyFilters();
	C3D_TexFlush(&m_tex);
	return true;
}

void Citro3D_Texture::saveToCache(const std::string& path, TexelFormat format, int levels) const {
	u32 size = 0;
	const void* src = C3D_TexGetImagePtr(const_cast<C3D_Tex*>(&m_tex), m_tex.data, -1, &size);
	if (!src || !size) return;
	FILE* f = fopen(path.c_str(), "wb");
	if (!f) return;
	TextureCacheHeader header;
	header.magic = TEXTURE_CACHE_MAGIC;
	header.width = (uint16_t)m_width;
	header.height = (uint16_t)m_height;
	header.format = (uint8_t)format;
	header.levels = (uint8_t)levels;
	header.padding = 0;
	header.bytes = size;
	if (fwrite(&header, sizeof(header), 1, f) == 1) fwrite(src, 1, size, f);
	fclose(f);
}

Citro3D_Texture::Citro3D_Texture(Citro3D_Context* ctx, int width, int height) :
	m_owner(ctx), m_width(width), m_height(height), m_valid(false), m_renderTarget(true), m_alpha(true), m_meanRed(-1.f), m_bytes(0)
{
	if (m_owner) m_owner->registerTexture(this);
	m_width = picaTextureSize(width, ctx->maxTextureSize());
	m_height = picaTextureSize(height, ctx->maxTextureSize());
	m_valid = C3D_TexInitVRAM(&m_tex, (u16)m_width, (u16)m_height, GPU_RGBA8);
	if (!m_valid) {
		printf("[citro3d] no VRAM for a %dx%d render target\n", m_width, m_height);
		return;
	}
	m_bytes = (size_t)m_width * m_height * 4;
	C3D_TexSetFilter(&m_tex, GPU_LINEAR, GPU_LINEAR);
	C3D_TexSetWrap(&m_tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
}

float Citro3D_Texture::meanRed() {
	if (m_meanRed >= 0.f) return m_meanRed;
	m_meanRed = 1.f;
	if (!m_valid || m_renderTarget) return m_meanRed;
	u32 size = 0;
	const uint8_t* data = (const uint8_t*)C3D_Tex2DGetImagePtr(&m_tex, 0, &size);
	const size_t texels = (size_t)m_width * m_height;
	if (!data || !texels) return m_meanRed;
	uint64_t sum = 0;
	if (m_tex.fmt == GPU_RGBA8) {
		for (size_t i = 0; i < texels; ++i) sum += data[i * 4 + 3];
		m_meanRed = (float)sum / (255.f * (float)texels);
	} else if (m_tex.fmt == GPU_RGB565) {
		for (size_t i = 0; i < texels; ++i) sum += (unsigned)((data[i * 2] | (data[i * 2 + 1] << 8)) >> 11);
		m_meanRed = (float)sum / (31.f * (float)texels);
	}
	return m_meanRed;
}

C3D_Tex* Citro3D_Texture::projectiveHandle() {
	if (!m_valid) return 0;
	m_tex.param = (m_tex.param & ~GPU_TEXTURE_MODE(7)) | GPU_TEXTURE_MODE(GPU_TEX_PROJECTION);
	return &m_tex;
}

void Citro3D_Texture::createChecker() {
	m_width = m_height = 8;
	if (!C3D_TexInit(&m_tex, 8, 8, GPU_RGBA8)) return;
	m_valid = true;
	uint8_t px[8 * 8 * 4];
	for (int y = 0; y < 8; ++y)
		for (int x = 0; x < 8; ++x) {
			uint8_t* p = px + ((size_t)y * 8 + x) * 4;
			const bool c = (((x / 2) + (y / 2)) & 1) != 0;
			p[0] = c ? 255 : 90; p[1] = c ? 0 : 90; p[2] = c ? 255 : 90; p[3] = 255;
		}
	std::vector<uint8_t> tiled(8 * 8 * 4);
	tileLevel(px, 8, 8, TexelFormat::RGBA8, &tiled[0]);
	C3D_TexUpload(&m_tex, &tiled[0]);
	C3D_TexSetFilter(&m_tex, GPU_NEAREST, GPU_NEAREST);
	C3D_TexFlush(&m_tex);
}

Citro3D_Texture::~Citro3D_Texture() {
	if (m_owner) {
		m_owner->textureBytes -= std::min(m_bytes, m_owner->textureBytes);
		m_owner->unregisterTexture(this);
	}
	if (m_valid && !citro3dShuttingDown) C3D_TexDelete(&m_tex);
}

void Citro3D_Texture::blt(int x, int y, const void* data, int pitch, int w, int h, const SurfaceFormat& fmt, const void*, const SurfaceFormat&) {
	if (!m_valid || !data || fmt.type() != SurfaceFormat::SURFACE_A8R8G8B8) return;
	if (x != 0 || y != 0 || w != m_width || h != m_height) return;
	std::vector<uint8_t> rgba((size_t)w * h * 4);
	for (int j = 0; j < h; ++j) {
		const uint8_t* s = (const uint8_t*)data + (size_t)j * pitch;
		for (int i = 0; i < w; ++i) {
			uint8_t* d = &rgba[((size_t)j * w + i) * 4];
			d[0] = s[i * 4 + 2]; d[1] = s[i * 4 + 1]; d[2] = s[i * 4 + 0]; d[3] = s[i * 4 + 3];
		}
	}
	std::vector<uint8_t> tiled(rgba.size());
	tileLevel(&rgba[0], w, h, TexelFormat::RGBA8, &tiled[0]);
	C3D_TexUpload(&m_tex, &tiled[0]);
	C3D_TexFlush(&m_tex);
}

bool Citro3D_Context::writeReport(const std::string& path) const {
	FILE* f = fopen(path.c_str(), "w");
	if (!f) return false;
	fprintf(f, "textures %d ok %d failed, %u KB\n", texturesLoaded, texturesFailed, (unsigned)(textureBytes / 1024));
	fprintf(f, "primitives %d\n", primitiveCount);
	fprintf(f, "effects %d ok %d fallback, %d textures from cache\n\n", effectsLoaded, effectsFallback, texturesCached);
	for (const std::string& line : m_report) fprintf(f, "%s\n", line.c_str());
	fclose(f);
	return true;
}

Citro3D_Context::Citro3D_Context(int width, int height) :
	time(0.f), fogRange(0.f, 0.f, 0.f, 0.f), fogColor(1.f, 1.f, 1.f, 1.f),
	texturesLoaded(0), texturesFailed(0), effectsLoaded(0), effectsFallback(0), texturesCached(0), textureBytes(0), textureTicks(0), shaderTicks(0), primitiveTicks(0), passTicks(0), uploadTicks(0), sortTicks(0), drawTicks(0), passCount(0), primitiveCount(0),
	mirrored(false), flipTextures(false), invertCulling(false), disableAlphaTest(false),
	debugMode(0), lightmapMode(0), meshLimit(0), meshesDrawn(0), frameIndex(0), combinerUse{ 0, 0, 0, 0 }, swapUV(false), isolatedMaterial{ 0 },
	passFilter(0), waterRipples(true), specularEnabled(true), sortCache(true), sortTolerance(4.f), sortsDone(0), sortsReused(0), fogStrength(0.5f), eyeOffset(0.f), eyeFocus(500.f), eyeShift(0.f),
	m_width(width), m_height(height), m_platformId(5), m_maxTextureSize(512),
	m_viewport(0, 0, width, height), m_proj(1.f), m_target(0), m_targetWidth(width), m_targetHeight(height),
	m_screenTarget(0), m_screenWidth(width), m_screenHeight(height), m_fogRamp(0)
{
	m_shaderBinary = DVLB_ParseFile((u32*)scene_shbin, scene_shbin_size);
	shaderProgramInit(&m_program);
	shaderProgramSetVsh(&m_program, &m_shaderBinary->DVLE[0]);
	C3D_BindProgram(&m_program);

	static const char* const UNIFORMS[] = { "totalMtx", "worldMtx", "lightPos", "diffuseColor", "ambientColor", "fogRange", "fogColor", "texScale", "uvSwap", "reflScale", "texOffset", "colorMix", "cameraPos", "specParams", "eyeFix", "projectReflection" };
	static_assert(sizeof(UNIFORMS) / sizeof(UNIFORMS[0]) == U_COUNT, "one name per uniform");
	for (int i = 0; i < U_COUNT; ++i) m_uniforms[i] = shaderInstanceGetUniformLocation(m_program.vertexShader, UNIFORMS[i]);

	C3D_AttrInfo* attr = C3D_GetAttrInfo();
	AttrInfo_Init(attr);
	AttrInfo_AddLoader(attr, 0, GPU_FLOAT, 3);
	AttrInfo_AddLoader(attr, 1, GPU_FLOAT, 2);
	AttrInfo_AddLoader(attr, 2, GPU_FLOAT, 2);
	AttrInfo_AddLoader(attr, 3, GPU_FLOAT, 3);
	AttrInfo_AddLoader(attr, 4, GPU_FLOAT, 4);

	C3D_DepthMap(true, -1.f, 0.f);
	C3D_DepthTest(true, GPU_GREATER, GPU_WRITE_ALL);
	C3D_CullFace(GPU_CULL_BACK_CCW);
}

Citro3D_Context::~Citro3D_Context() {
	for (Citro3D_Texture* t : m_textures) t->detachOwner();
	m_textures.clear();
	if (citro3dShuttingDown) return;
	for (auto& kv : m_textureTargets) C3D_RenderTargetDelete(kv.second);
	m_textureTargets.clear();
	for (auto& kv : m_neutral) {
		C3D_TexDelete(kv.second);
		delete kv.second;
	}
	if (m_fogRamp) {
		C3D_TexDelete(m_fogRamp);
		delete m_fogRamp;
	}
	shaderProgramFree(&m_program);
	DVLB_Free(m_shaderBinary);
}

void Citro3D_Context::unregisterTexture(Citro3D_Texture* t) {
	m_textures.erase(t);
	const auto it = m_textureTargets.find(t);
	if (it == m_textureTargets.end()) return;
	if (m_target == it->second) m_target = m_screenTarget;
	if (!citro3dShuttingDown) C3D_RenderTargetDelete(it->second);
	m_textureTargets.erase(it);
}

C3D_Tex* Citro3D_Context::neutralTexture(const std::string& sampler) {
	uint8_t c[4] = { 255, 255, 255, 255 };
	if (sampler == "REFLMAP" || sampler == "REFRACMAP") { c[0] = c[1] = c[2] = 0; }
	else if (sampler == "NORMALMAP") { c[0] = 128; c[1] = 128; c[2] = 255; }
	else if (sampler == "SIMAP") { c[0] = c[1] = c[2] = 128; }
	const std::string key(sampler == "REFLMAP" || sampler == "REFRACMAP" || sampler == "NORMALMAP" || sampler == "SIMAP" ? sampler : "WHITE");
	C3D_Tex*& tex = m_neutral[key];
	if (!tex) {
		tex = new C3D_Tex;
		if (!C3D_TexInit(tex, 8, 8, GPU_RGBA8)) {
			delete tex;
			tex = 0;
			return 0;
		}
		uint8_t px[8 * 8 * 4];
		for (int i = 0; i < 64; ++i) memcpy(px + i * 4, c, 4);
		std::vector<uint8_t> tiled(sizeof(px));
		tileLevel(px, 8, 8, TexelFormat::RGBA8, &tiled[0]);
		C3D_TexUpload(tex, &tiled[0]);
		C3D_TexSetFilter(tex, GPU_NEAREST, GPU_NEAREST);
		C3D_TexFlush(tex);
	}
	return tex;
}

C3D_Tex* Citro3D_Context::fogRamp() {
	if (m_fogRamp) return m_fogRamp;
	const int w = 256, h = 8;
	C3D_Tex* tex = new C3D_Tex;
	if (!C3D_TexInit(tex, w, h, GPU_RGBA8)) {
		delete tex;
		return 0;
	}
	std::vector<uint8_t> px((size_t)w * h * 4, 255);
	for (int y = 0; y < h; ++y)
		for (int x = 0; x < w; ++x) px[((size_t)y * w + x) * 4 + 3] = (uint8_t)x;
	std::vector<uint8_t> tiled(px.size());
	tileLevel(&px[0], w, h, TexelFormat::RGBA8, &tiled[0]);
	C3D_TexUpload(tex, &tiled[0]);
	C3D_TexSetFilter(tex, GPU_LINEAR, GPU_LINEAR);
	C3D_TexSetWrap(tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
	C3D_TexFlush(tex);
	m_fogRamp = tex;
	return tex;
}

std::string Citro3D_Context::resolve(const std::string& dir, const std::string& name) const {
	std::string n = name;
	std::replace(n.begin(), n.end(), '\\', '/');
	if (fileExists(n)) return n;
	const std::string b = baseName(n);
	if (!dir.empty() && fileExists(redbound::joinPath(dir, b))) return redbound::joinPath(dir, b);
	return std::string();
}

Citro3D_Effect* Citro3D_Context::fallbackEffect() {
	if (!m_fallback) {
		m_fallback = new Citro3D_Effect;
		m_fallback->name = "(fallback)";
		m_fallback->priority = 0;
		m_fallback->sort = Shader::SORT_NONE;
		m_fallback->fallback = true;
		m_fallback->lit = false;
		m_fallback->ambient = m_fallback->diffuse = m_fallback->specular = m_fallback->shininessMap = false;
		m_fallback->lightmap = true;
		m_fallback->textured = true;
		m_fallback->moveUV = false;
		m_fallback->multiplyDiffuse = false;
		m_fallback->fog = true;
		m_fallback->transform = true;
		m_fallback->vertexColor = true;
		redbound::PassRecipe r;
		r.combiner = PassCombiner::Texture;
		r.baseSampler = "BASEMAP";
		r.samplers.push_back("BASEMAP");
		m_fallback->techniqueNames.push_back("Default");
		m_fallback->techniques.push_back(std::vector<redbound::PassRecipe>(1, r));
	}
	return m_fallback;
}

Citro3D_Effect* Citro3D_Context::loadEffect(const std::string& file, int flags) {
	char key[32];
	snprintf(key, sizeof(key), "#%d", flags);
	const std::string k = file + key;
	const auto it = m_effects.find(k);
	if (it != m_effects.end()) return it->second;

	redbound::Effect fx;
	std::vector<std::string> extra;
	if (!redbound::parseEffect(file, extra, fx)) {
		printf("[citro3d] effect '%s': %s\n", baseName(file).c_str(), fx.error.c_str());
		++effectsFallback;
		return m_effects[k] = fallbackEffect();
	}
	P(Citro3D_Effect) e = new Citro3D_Effect;
	e->name = file;
	e->fallback = false;
	auto defined = [&](const char* name) {
		for (const std::string& d : fx.defines)
			if (d.compare(0, d.find(' '), name) == 0) return true;
		return false;
	};
	e->lit = !defined("DISABLE_LIGHTING");
	e->ambient = e->lit && !defined("DISABLE_AMBIENT");
	e->diffuse = e->lit && !defined("DISABLE_DIFFUSE");
	e->specular = e->lit && !defined("DISABLE_SPECULAR");
	e->shininessMap = defined("ENABLE_SHININESS_MAP");
	e->lightmap = defined("ENABLE_LIGHTMAP");
	e->multiplyDiffuse = defined("MULTIPLY_BY_DIFFUSEC");
	e->fog = !defined("DISABLE_FOG");
	e->transform = !defined("DISABLE_TRANSFORM");
	e->vertexColor = defined("ENABLE_VERTEXCOLOR");
	e->textured = !defined("DISABLE_TEXTURE");
	e->moveUV = defined("ENABLE_MOVEUV");
	e->priority = fx.globals.count("priority") ? atoi(fx.globals["priority"].c_str()) : 0;
	std::string sort = fx.globals.count("sort") ? fx.globals["sort"] : "";
	std::transform(sort.begin(), sort.end(), sort.begin(), ::toupper);
	e->sort = sort == "BACKTOFRONT" ? Shader::SORT_BACKTOFRONT : sort == "FRONTTOBACK" ? Shader::SORT_FRONTTOBACK :
	          sort == "INSIDEOUT" ? Shader::SORT_INSIDEOUT : sort == "OUTSIDEIN" ? Shader::SORT_OUTSIDEIN : Shader::SORT_NONE;

	const bool water = baseName(file).compare(0, 5, "water") == 0;
	for (size_t t = 0; t < fx.techniques.size(); ++t) {
		std::vector<redbound::PassRecipe> passes;
		for (size_t p = 0; p < fx.techniques[t].passes.size(); ++p) {
			const redbound::EffectPass& ep = fx.techniques[t].passes[p];
			std::string source, err;
			if (!redbound::buildShaderSource(ep.pixelShaderPath, fx.defines, true, source, err))
				printf("[citro3d] %s: %s\n", baseName(ep.pixelShaderPath).c_str(), err.c_str());
			const redbound::PassRecipe recipe = makePassRecipe(source, ep.states, water || fx.techniques[t].name == "Water");
			char note[384];
			std::string samplerList;
			for (const std::string& n : recipe.samplers) samplerList += (samplerList.empty() ? "" : "+") + n;
			snprintf(note, sizeof(note), "fx %s / %s / %s : %s base=%s lm=%s [%s] cull=%d depth=%d/%d blend=%d/%d/%d alpha=%d",
			         baseName(file).c_str(), fx.techniques[t].name.c_str(), ep.name.c_str(), combinerName(recipe.combiner),
			         recipe.baseSampler.empty() ? "-" : recipe.baseSampler.c_str(),
			         recipe.lightmapSampler.empty() ? "-" : recipe.lightmapSampler.c_str(),
			         samplerList.empty() ? "-" : samplerList.c_str(), (int)recipe.cull, (int)recipe.depthWrite,
			         (int)recipe.depthFunc, (int)recipe.blend, (int)recipe.blendSrc, (int)recipe.blendDst, (int)recipe.alphaTest);
			e->report.push_back(note);
			passes.push_back(recipe);
		}
		e->techniqueNames.push_back(fx.techniques[t].name);
		e->techniques.push_back(passes);
	}
	for (const std::string& line : e->report) report(line);
	++effectsLoaded;
	m_effects[k] = e;
	return e;
}

Shader* Citro3D_Context::createShader(const String& name, int flags) {
	const u64 started = svcGetSystemTick();
	struct TickGuard {
		uint64_t* total;
		u64 started;
		~TickGuard() { *total += svcGetSystemTick() - started; }
	} guard{ &shaderTicks, started };
	std::string file = resolve(m_shaderDir, name.c_str());
	if (file.empty()) file = resolve(m_shaderDir, std::string(name.c_str()) + ".fx");
	Citro3D_Effect* e;
	if (file.empty()) {
		if (m_missingEffects.insert(name.c_str()).second)
			printf("[citro3d] effect '%s' not found\n", name.c_str());
		++effectsFallback;
		e = fallbackEffect();
	} else {
		e = loadEffect(file, flags);
	}
	return new Citro3D_Shader(this, e);
}

Primitive* Citro3D_Context::createPrimitive(Primitive::PrimType prim, const VertexFormat& vf, int vertices, int indices, UsageFlags) {
	const u64 started = svcGetSystemTick();
	Primitive* p = new Citro3D_Primitive(this, prim, vf, vertices, indices);
	primitiveTicks += svcGetSystemTick() - started;
	++primitiveCount;
	return p;
}

Primitive* Citro3D_Context::getDynamicPrimitive(Primitive::PrimType prim, const VertexFormat& vf, int vertices, int indices) {
	return new Citro3D_Primitive(this, prim, vf, vertices, indices);
}

Texture* Citro3D_Context::createTexture(int width, int height, const SurfaceFormat&, Palette*, int) {
	return new Citro3D_Texture(this, width, height);
}

Texture* Citro3D_Context::createTexture(const String& filename) {
	std::string f = resolve(m_textureDir, filename.c_str());
	if (f.empty()) {
		const std::string n = baseName(filename.c_str());
		const size_t dot = n.find_last_of('.');
		if (dot != std::string::npos) f = resolve(m_textureDir, n.substr(0, dot) + ".pvr");
	}
	if (f.empty()) f = filename.c_str();
	return new Citro3D_Texture(this, f.c_str());
}

void Citro3D_Context::setTarget(C3D_RenderTarget* target, int width, int height) {
	m_screenTarget = target;
	m_screenWidth = width;
	m_screenHeight = height;
	m_target = target;
	m_targetWidth = width;
	m_targetHeight = height;
	C3D_FrameDrawOn(target);
	m_viewport = Rect(0, 0, width, height);
}

void Citro3D_Context::setViewport(const Rect& r) {
	m_viewport = r;
	if (r.left() == 0 && r.top() == 0 && r.width() >= m_targetWidth && r.height() >= m_targetHeight) return;
	C3D_SetViewport((u32)r.top(), (u32)r.left(), (u32)r.height(), (u32)r.width());
}

void Citro3D_Context::setPerspectiveProjection(float hfov, float front, float back, float aspect) {
	m_proj.setPerspectiveProjection(hfov, front, back, aspect);
	for (int c = 0; c < 4; ++c)
		m_proj(2, c) = m_proj(2, c) - m_proj(3, c);
	eyeShift = 0.f;
	if (eyeOffset != 0.f && eyeFocus > 0.f) {
		eyeShift = m_proj(0, 0) * eyeOffset;
		m_proj(0, 2) += eyeShift / eyeFocus;
		m_proj(0, 3) -= eyeShift;
	}
}

void Citro3D_Context::setOrthographicProjection(bool enabled) {
	if (enabled) m_proj = float4x4(1.f);
}

void Citro3D_Context::setRenderTarget(Texture* target) {
	Citro3D_Texture* t = dynamic_cast<Citro3D_Texture*>(target);
	C3D_RenderTarget* rt = 0;
	if (t && t->renderTarget() && t->handle()) {
		C3D_RenderTarget*& cached = m_textureTargets[t];
		if (!cached) cached = C3D_RenderTargetCreateFromTex(t->handle(), GPU_TEXFACE_2D, 0, GPU_RB_DEPTH16);
		rt = cached;
		if (!rt) m_textureTargets.erase(t);
	}
	if (rt) {
		m_target = rt;
		m_targetWidth = t->width();
		m_targetHeight = t->height();
	} else {
		m_target = m_screenTarget;
		m_targetWidth = m_screenWidth;
		m_targetHeight = m_screenHeight;
	}
	if (m_target) C3D_FrameDrawOn(m_target);
	m_viewport = Rect(0, 0, m_targetWidth, m_targetHeight);
}

void Citro3D_Context::clear(int color) {
	if (!m_target) return;
	const u32 rgba = (u32)(((color & 0xFF0000) << 8) | ((color & 0xFF00) << 8) | ((color & 0xFF) << 8) | 0xFF);
	C3D_RenderTargetClear(m_target, C3D_CLEAR_ALL, rgba, 0);
}

void Citro3D_Context::present(int) {}

const char* Citro3D_Shader::paramName(ParamType p) {
	switch (p) {
	case PARAM_CAMERAP: return "CAMERAP";
	case PARAM_WORLDTM: return "WORLDTM";
	case PARAM_VIEWTM: return "VIEWTM";
	case PARAM_VIEWTMINV: return "VIEWTMINV";
	case PARAM_VIEWPROJTM: return "VIEWPROJTM";
	case PARAM_PROJTM: return "PROJTM";
	case PARAM_TOTALTM: return "TOTALTM";
	case PARAM_BONEWORLDTM: return "BONEWORLDTM";
	default: break;
	}
	static const char* const LP[] = { "LIGHTP0", "LIGHTP1", "LIGHTP2", "LIGHTP3", "LIGHTP4", "LIGHTP5", "LIGHTP6", "LIGHTP7" };
	static const char* const LC[] = { "LIGHTC0", "LIGHTC1", "LIGHTC2", "LIGHTC3", "LIGHTC4", "LIGHTC5", "LIGHTC6", "LIGHTC7" };
	if (p >= PARAM_LIGHTP0 && p <= PARAM_LIGHTP7) return LP[p - PARAM_LIGHTP0];
	if (p >= PARAM_LIGHTC0 && p <= PARAM_LIGHTC7) return LC[p - PARAM_LIGHTC0];
	return "";
}

Citro3D_Shader::Citro3D_Shader(Citro3D_Context* ctx, Citro3D_Effect* fx) :
	m_ctx(ctx), m_fx(fx), m_technique(0), m_activeTechnique(0), m_sort(fx->sort), m_recipe(0),
	m_samplersDirty(true), m_samplerRecipe(0), m_samplerCombiner(redbound::PassCombiner::VertexColor)
{
}

Shader* Citro3D_Shader::clone() const {
	Citro3D_Shader* s = new Citro3D_Shader(m_ctx, m_fx);
	s->m_technique = m_technique;
	s->m_sort = m_sort;
	s->m_name = m_name;
	s->m_values = m_values;
	return s;
}

void Citro3D_Shader::setTechnique(const char* name) {
	const int i = m_fx->findTechnique(name);
	if (i >= 0) m_technique = i;
}

Citro3D_Shader::Value& Citro3D_Shader::value(const char* n, Value::Kind k) {
	auto it = m_values.find(n);
	if (it == m_values.end()) {
		it = m_values.emplace(n, Value()).first;
		it->second.kind = k;
		if (k == Value::TEX) m_samplersDirty = true;
	} else if (it->second.kind != k) {
		if (k == Value::TEX || it->second.kind == Value::TEX) m_samplersDirty = true;
		it->second.kind = k;
	}
	return it->second;
}

const Citro3D_Shader::Value* Citro3D_Shader::find(const char* n, Value::Kind k) const {
	const auto it = m_values.find(n);
	return it != m_values.end() && it->second.kind == k ? &it->second : 0;
}

void Citro3D_Shader::setTexture(ParamType p, BaseTexture* t) { setTexture(paramName(p), t); }

void Citro3D_Shader::setTexture(const char* name, BaseTexture* t) {
	Value& v = value(name, Value::TEX);
	if ((v.tex == 0) != (t == 0)) m_samplersDirty = true;
	v.tex = t;
}
void Citro3D_Shader::setMatrix(ParamType p, const float4x4& m) { setMatrix(paramName(p), m); }

void Citro3D_Shader::setMatrix(const char* name, const float4x4& m) {
	Value& v = value(name, Value::MAT);
	for (int r = 0; r < 4; ++r)
		for (int c = 0; c < 4; ++c) v.v[r * 4 + c] = m(r, c);
}

void Citro3D_Shader::setMatrixArray(ParamType, float4x4**, int) {}
void Citro3D_Shader::setVector(ParamType p, const float4& x) { setVector(paramName(p), x); }

void Citro3D_Shader::setVector(const char* name, const float4& x) {
	Value& v = value(name, Value::VEC);
	v.v[0] = x.x; v.v[1] = x.y; v.v[2] = x.z; v.v[3] = x.w;
}

void Citro3D_Shader::setFloat(ParamType p, float f) { setFloat(paramName(p), f); }

void Citro3D_Shader::setFloat(const char* name, float f) {
	Value& v = value(name, Value::VEC);
	v.v[0] = v.v[1] = v.v[2] = v.v[3] = f;
}

BaseTexture* Citro3D_Shader::getTexture(const char* name) {
	const Value* v = find(name, Value::TEX);
	return v ? (BaseTexture*)v->tex : 0;
}

float4x4 Citro3D_Shader::getMatrix(const char* name) {
	const Value* v = find(name, Value::MAT);
	float4x4 m(1.f);
	if (v)
		for (int r = 0; r < 4; ++r)
			for (int c = 0; c < 4; ++c) m(r, c) = v->v[r * 4 + c];
	return m;
}

float4 Citro3D_Shader::getVector(const char* name) {
	const Value* v = find(name, Value::VEC);
	if (!v) return float4(0, 0, 0, 0);
	return float4(v->v[0], v->v[1], v->v[2], v->v[3]);
}

float Citro3D_Shader::getFloat(const char* name) { return getVector(name).x; }

int Citro3D_Shader::begin() {
	m_activeTechnique = m_technique;
	if (!m_ctx->forcedTechnique.empty()) {
		m_activeTechnique = m_fx->findTechnique(m_ctx->forcedTechnique);
		if (m_fx->fallback) m_activeTechnique = 0;
		if (m_activeTechnique < 0) return 0;
	}
	return (int)m_fx->techniques[m_activeTechnique].size();
}

void Citro3D_Shader::applyStates(const redbound::PassRecipe& r) {
	const bool sky = materialIsSky(m_name.c_str());
	CullMode cull = sky ? CullMode::None : r.cull;
	if (m_ctx->mirrored) cull = cull == CullMode::Back ? CullMode::Front : cull == CullMode::Front ? CullMode::Back : cull;
	if (m_ctx->invertCulling) cull = cull == CullMode::Back ? CullMode::Front : cull == CullMode::Front ? CullMode::Back : cull;
	C3D_CullFace(cull == CullMode::None ? GPU_CULL_NONE : cull == CullMode::Front ? GPU_CULL_FRONT_CCW : GPU_CULL_BACK_CCW);

	C3D_DepthTest(true, depthFunc(r.overlay ? CompareFunc::LessEqual : r.depthFunc, true),
	              r.depthWrite ? GPU_WRITE_ALL : GPU_WRITE_COLOR);

	float offset = 0.f;
	switch (materialDepthBias(m_name.c_str(), r)) {
	case DepthBias::Overlay: offset = 0.0025f; break;
	case DepthBias::DecalNear: offset = 0.0006f; break;
	case DepthBias::DecalFar: offset = 0.0012f; break;
	default: break;
	}
	C3D_DepthMap(true, -1.f, offset);

	if (r.blend) {
		C3D_AlphaBlend(blendEquation(r.blendEquation), blendEquation(r.blendEquation),
		               blendFactor(r.blendSrc), blendFactor(r.blendDst), blendFactor(r.blendSrc), blendFactor(r.blendDst));
	} else {
		C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
	}
	C3D_AlphaTest(r.alphaTest && !r.blend && !m_ctx->disableAlphaTest, GPU_GREATER, 127);
}

static bool isAuxiliary(const std::string& name) {
	return name == "SIMAP" || name == "NORMALMAP" || name == "REFLMAP" || name == "REFRACMAP" ||
	       name == "DEPTHMAP" || name == "SHININESSMAP" || name == "GLOSSINESSMAP";
}

redbound::PassCombiner Citro3D_Shader::resolveSamplers(const redbound::PassRecipe& r, std::string& base, std::string& lightmap) const {
	std::vector<std::string> provided;
	for (const auto& kv : m_values)
		if (kv.second.kind == Value::TEX && kv.second.tex) provided.push_back(kv.first);

	lightmap.clear();
	base.clear();
	if (m_fx->lightmap)
		for (const std::string& n : provided)
			if (n == "SIMAP") lightmap = n;
	static const char* const BASE_NAMES[] = { "BASEMAP", "DIFFUSEMAP" };
	for (const char* n : BASE_NAMES)
		if (base.empty() && std::find(provided.begin(), provided.end(), n) != provided.end()) base = n;
	for (const std::string& n : provided)
		if (base.empty() && !isAuxiliary(n)) base = n;

	if (r.combiner == PassCombiner::Water) {
		base = "REFLMAP";
		lightmap.clear();
		return PassCombiner::Water;
	}
	if (!m_fx->textured) base.clear();
	if (base.empty() && lightmap.empty()) return PassCombiner::VertexColor;
	if (base.empty()) {
		base = lightmap;
		lightmap.clear();
		return PassCombiner::Texture;
	}
	return lightmap.empty() ? PassCombiner::Texture : PassCombiner::Lightmap;
}

static u8 unitByte(float v) { return (u8)(std::max(0.f, std::min(1.f, v)) * 255.f + 0.5f); }

void Citro3D_Shader::applyCombiner(redbound::PassCombiner combiner) {
	C3D_TexEnv* first = C3D_GetTexEnv(0);
	C3D_TexEnvInit(first);
	C3D_TexEnv* second = C3D_GetTexEnv(1);
	C3D_TexEnvInit(second);
	C3D_TexEnvScale(first, C3D_Both, GPU_TEVSCALE_1);
	C3D_TexEnvScale(second, C3D_Both, GPU_TEVSCALE_1);
	for (int i = 2; i < 6; ++i) {
		C3D_TexEnv* env = C3D_GetTexEnv(i);
		C3D_TexEnvInit(env);
		C3D_TexEnvSrc(env, C3D_Both, GPU_PREVIOUS, GPU_PREVIOUS, GPU_PREVIOUS);
		C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
	}

	switch (combiner) {
	case PassCombiner::VertexColor:
		C3D_TexEnvSrc(first, C3D_Both, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
		C3D_TexEnvFunc(first, C3D_Both, GPU_REPLACE);
		C3D_TexEnvSrc(second, C3D_Both, GPU_PREVIOUS, GPU_PREVIOUS, GPU_PREVIOUS);
		C3D_TexEnvFunc(second, C3D_Both, GPU_REPLACE);
		break;
	case PassCombiner::Lightmap:
		applyLightmapStages(first, second);
		break;
	case PassCombiner::Water:
		applyWaterStages(first, second);
		break;
	default:
		C3D_TexEnvSrc(first, C3D_Both, GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
		C3D_TexEnvFunc(first, C3D_Both, GPU_MODULATE);
		C3D_TexEnvSrc(second, C3D_Both, GPU_PREVIOUS, GPU_PREVIOUS, GPU_PREVIOUS);
		C3D_TexEnvFunc(second, C3D_Both, GPU_REPLACE);
		if (specularActive()) {
			const float4 spec = specularColor();
			C3D_TexEnvSrc(first, C3D_Alpha, GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
			C3D_TexEnvFunc(first, C3D_Alpha, GPU_REPLACE);
			C3D_TexEnvSrc(second, C3D_RGB, GPU_PRIMARY_COLOR, GPU_CONSTANT, GPU_PREVIOUS);
			C3D_TexEnvOpRgb(second, GPU_TEVOP_RGB_SRC_ALPHA, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_COLOR);
			C3D_TexEnvFunc(second, C3D_RGB, GPU_MULTIPLY_ADD);
			C3D_TexEnvColor(second, (u32)unitByte(spec.x) | ((u32)unitByte(spec.y) << 8) | ((u32)unitByte(spec.z) << 16) | 0xFF000000u);
		}
		break;
	}
	if (fogActive()) {
		C3D_TexEnv* fog = C3D_GetTexEnv(5);
		C3D_TexEnvSrc(fog, C3D_RGB, GPU_CONSTANT, GPU_PREVIOUS, GPU_TEXTURE2);
		C3D_TexEnvOpRgb(fog, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_ALPHA);
		C3D_TexEnvFunc(fog, C3D_RGB, GPU_INTERPOLATE);
		C3D_TexEnvColor(fog, (u32)unitByte(m_ctx->fogColor.x) | ((u32)unitByte(m_ctx->fogColor.y) << 8) | ((u32)unitByte(m_ctx->fogColor.z) << 16) | 0xFF000000u);
	}
}

bool Citro3D_Shader::fogActive() const {
	return m_fx->fog && m_ctx->fogStrength > 0.f && m_ctx->fogRange.z > 0.f && m_ctx->debugMode == 0;
}

bool Citro3D_Shader::specularActive() const {
	return m_fx->specular && m_ctx->specularEnabled && m_ctx->debugMode != 2 && m_ctx->debugMode != 1;
}

float4 Citro3D_Shader::specularColor() {
	float4 color = has("SPECULARC") ? getVector("SPECULARC") : float4(1.f, 1.f, 1.f, 1.f);
	float shininess = has("SHININESS") ? getFloat("SHININESS") : 0.3f;
	if (m_fx->shininessMap) {
		const Value* t = find("SHININESSMAP", Value::TEX);
		Citro3D_Texture* map = t ? dynamic_cast<Citro3D_Texture*>((BaseTexture*)t->tex) : 0;
		shininess = map ? map->meanRed() : 1.f;
	}
	return float4(color.x * shininess, color.y * shininess, color.z * shininess, 1.f);
}

static void setRows(C3D_Mtx& out, const float* rowMajor) {
	for (int row = 0; row < 4; ++row) {
		const float x = rowMajor ? rowMajor[row * 4 + 0] : (row == 0 ? 1.f : 0.f);
		const float y = rowMajor ? rowMajor[row * 4 + 1] : (row == 1 ? 1.f : 0.f);
		const float z = rowMajor ? rowMajor[row * 4 + 2] : (row == 2 ? 1.f : 0.f);
		const float w = rowMajor ? rowMajor[row * 4 + 3] : (row == 3 ? 1.f : 0.f);
		out.r[row].x = x;
		out.r[row].y = y;
		out.r[row].z = z;
		out.r[row].w = w;
	}
}


void Citro3D_Shader::applyWaterStages(C3D_TexEnv* first, C3D_TexEnv* second) {
	float4 diffuse = getVector("DIFFUSEC");
	if (!has("DIFFUSEC")) diffuse = float4(0.f, 0.f, 0.f, 1.f);
	const u32 color = (u32)unitByte(diffuse.x) | ((u32)unitByte(diffuse.y) << 8) | ((u32)unitByte(diffuse.z) << 16) | ((u32)unitByte(diffuse.w) << 24);
	C3D_TexEnvSrc(first, C3D_RGB, GPU_TEXTURE0, GPU_TEXTURE0, GPU_PRIMARY_COLOR);
	C3D_TexEnvFunc(first, C3D_RGB, GPU_MODULATE);
	C3D_TexEnvSrc(first, C3D_Alpha, GPU_CONSTANT, GPU_CONSTANT, GPU_CONSTANT);
	C3D_TexEnvFunc(first, C3D_Alpha, GPU_REPLACE);
	C3D_TexEnvColor(first, color);
	if (m_ctx->waterRipples && m_ctx->waterNormal && m_ctx->debugMode != 1) {
		C3D_TexEnvSrc(second, C3D_RGB, GPU_PREVIOUS, GPU_TEXTURE1, GPU_PRIMARY_COLOR);
		C3D_TexEnvOpRgb(second, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_R, GPU_TEVOP_RGB_SRC_COLOR);
		C3D_TexEnvFunc(second, C3D_RGB, GPU_MODULATE);
		C3D_TexEnvScale(second, C3D_RGB, GPU_TEVSCALE_2);
	}
	C3D_TexEnv* third = C3D_GetTexEnv(2);
	C3D_TexEnvSrc(third, C3D_RGB, GPU_PREVIOUS, GPU_CONSTANT, GPU_PRIMARY_COLOR);
	C3D_TexEnvFunc(third, C3D_RGB, GPU_ADD);
	C3D_TexEnvSrc(third, C3D_Alpha, GPU_PREVIOUS, GPU_PREVIOUS, GPU_PREVIOUS);
	C3D_TexEnvFunc(third, C3D_Alpha, GPU_REPLACE);
	C3D_TexEnvColor(third, color);
}

void Citro3D_Shader::applyLightmapStages(C3D_TexEnv* first, C3D_TexEnv* second) {
	C3D_TexEnvSrc(first, C3D_Both, GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
	C3D_TexEnvFunc(first, C3D_Both, GPU_MODULATE);
	C3D_TexEnvSrc(second, C3D_Alpha, GPU_PREVIOUS, GPU_PREVIOUS, GPU_PREVIOUS);
	C3D_TexEnvFunc(second, C3D_Alpha, GPU_REPLACE);

	switch (m_ctx->lightmapMode) {
	case 1:
		C3D_TexEnvSrc(second, C3D_RGB, GPU_PREVIOUS, GPU_TEXTURE1, GPU_PRIMARY_COLOR);
		C3D_TexEnvFunc(second, C3D_RGB, GPU_ADD_SIGNED);
		C3D_TexEnvScale(second, C3D_RGB, GPU_TEVSCALE_1);
		break;
	case 2:
		C3D_TexEnvSrc(second, C3D_RGB, GPU_PREVIOUS, GPU_PREVIOUS, GPU_PREVIOUS);
		C3D_TexEnvFunc(second, C3D_RGB, GPU_REPLACE);
		break;
	case 3: {
		C3D_TexEnvSrc(second, C3D_RGB, GPU_PREVIOUS, GPU_TEXTURE1, GPU_PRIMARY_COLOR);
		C3D_TexEnvFunc(second, C3D_RGB, GPU_ADD_SIGNED);
		C3D_TexEnv* third = C3D_GetTexEnv(2);
		C3D_TexEnvSrc(third, C3D_RGB, GPU_PREVIOUS, GPU_TEXTURE1, GPU_PRIMARY_COLOR);
		C3D_TexEnvFunc(third, C3D_RGB, GPU_ADD_SIGNED);
		break;
	}
	default:
		C3D_TexEnvSrc(first, C3D_Both, GPU_TEXTURE0, GPU_TEXTURE1, GPU_PRIMARY_COLOR);
		C3D_TexEnvFunc(first, C3D_RGB, GPU_MODULATE);
		C3D_TexEnvScale(first, C3D_RGB, GPU_TEVSCALE_2);
		C3D_TexEnvSrc(first, C3D_Alpha, GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
		C3D_TexEnvFunc(first, C3D_Alpha, GPU_MODULATE);
		C3D_TexEnvSrc(second, C3D_RGB, GPU_PREVIOUS, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
		C3D_TexEnvFunc(second, C3D_RGB, GPU_MODULATE);
		break;
	}
}

void Citro3D_Shader::applyUniforms(const redbound::PassRecipe& r, redbound::PassCombiner combiner, const std::string& base, const std::string& lightmap) {
	C3D_Mtx m;
	const Value* total = find("TOTALTM", Value::MAT);
	const Value* world = find("WORLDTM", Value::MAT);

	setRows(m, total && m_fx->transform ? total->v : 0);
	if (m_ctx->uniformLocation(Citro3D_Context::U_TOTAL_MTX) >= 0) C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, m_ctx->uniformLocation(Citro3D_Context::U_TOTAL_MTX), &m);

	setRows(m, world ? world->v : 0);
	if (m_ctx->uniformLocation(Citro3D_Context::U_WORLD_MTX) >= 0) C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, m_ctx->uniformLocation(Citro3D_Context::U_WORLD_MTX), &m);

	const float4 light = getVector("LIGHTP0");
	if (m_ctx->uniformLocation(Citro3D_Context::U_LIGHT_POS) >= 0)
		C3D_FVUnifSet(GPU_VERTEX_SHADER, m_ctx->uniformLocation(Citro3D_Context::U_LIGHT_POS), light.x, light.y, light.z, 1.f);

	const bool lit = m_fx->lit && m_ctx->debugMode != 2;
	float4 ambient(1.f, 1.f, 1.f, 1.f), lightColor(0.f, 0.f, 0.f, 0.f);
	if (lit) {
		ambient = m_fx->ambient ? (has("AMBIENTC") ? getVector("AMBIENTC") : float4(0.35f, 0.35f, 0.35f, 1.f)) : float4(0.f, 0.f, 0.f, 1.f);
		if (m_fx->diffuse) lightColor = has("LIGHTC0") ? getVector("LIGHTC0") : float4(1.f, 1.f, 1.f, 1.f);
		else ambient = float4(ambient.x + 1.f, ambient.y + 1.f, ambient.z + 1.f, 1.f);
		ambient.w = 1.f;
	} else if (m_fx->multiplyDiffuse) {
		ambient = has("DIFFUSEC") ? getVector("DIFFUSEC") : float4(1.f, 1.f, 1.f, 1.f);
	}
	if (m_ctx->uniformLocation(Citro3D_Context::U_DIFFUSE_COLOR) >= 0)
		C3D_FVUnifSet(GPU_VERTEX_SHADER, m_ctx->uniformLocation(Citro3D_Context::U_DIFFUSE_COLOR), lightColor.x, lightColor.y, lightColor.z, 0.f);
	if (m_ctx->uniformLocation(Citro3D_Context::U_AMBIENT_COLOR) >= 0)
		C3D_FVUnifSet(GPU_VERTEX_SHADER, m_ctx->uniformLocation(Citro3D_Context::U_AMBIENT_COLOR), ambient.x, ambient.y, ambient.z, ambient.w);
	const bool specular = specularActive() && combiner == PassCombiner::Texture;
	const float4 camera = getVector("CAMERAP");
	if (m_ctx->uniformLocation(Citro3D_Context::U_CAMERA_POS) >= 0) C3D_FVUnifSet(GPU_VERTEX_SHADER, m_ctx->uniformLocation(Citro3D_Context::U_CAMERA_POS), camera.x, camera.y, camera.z, 1.f);
	const float glossiness = has("GLOSSINESS") ? getFloat("GLOSSINESS") : 16.f;
	if (m_ctx->uniformLocation(Citro3D_Context::U_SPEC_PARAMS) >= 0)
		C3D_FVUnifSet(GPU_VERTEX_SHADER, m_ctx->uniformLocation(Citro3D_Context::U_SPEC_PARAMS), glossiness, specular ? 1.f : 0.f, specular ? 0.f : 1.f, 0.f);
	const bool fog = fogActive();
	if (m_ctx->uniformLocation(Citro3D_Context::U_FOG_RANGE) >= 0)
		C3D_FVUnifSet(GPU_VERTEX_SHADER, m_ctx->uniformLocation(Citro3D_Context::U_FOG_RANGE), fog ? m_ctx->fogRange.x : 0.f, fog ? m_ctx->fogRange.y : 0.f,
		              fog ? m_ctx->fogRange.z : 0.f, fog ? m_ctx->fogStrength : 0.f);
	if (m_ctx->uniformLocation(Citro3D_Context::U_EYE_FIX) >= 0 && combiner == PassCombiner::Water)
		C3D_FVUnifSet(GPU_VERTEX_SHADER, m_ctx->uniformLocation(Citro3D_Context::U_EYE_FIX), 2.f * m_ctx->eyeShift / m_ctx->eyeFocus, -2.f * m_ctx->eyeShift, 0.f, 0.f);
	if (fog)
		if (C3D_Tex* ramp = m_ctx->fogRamp()) C3D_TexBind(2, ramp);
	if (m_ctx->uniformLocation(Citro3D_Context::U_FOG_COLOR) >= 0)
		C3D_FVUnifSet(GPU_VERTEX_SHADER, m_ctx->uniformLocation(Citro3D_Context::U_FOG_COLOR), m_ctx->fogColor.x, m_ctx->fogColor.y, m_ctx->fogColor.z, 1.f);
	if (m_ctx->uniformLocation(Citro3D_Context::U_TEX_SCALE) >= 0)
		C3D_FVUnifSet(GPU_VERTEX_SHADER, m_ctx->uniformLocation(Citro3D_Context::U_TEX_SCALE), 1.f, 1.f, 1.f, 1.f);
	if (m_ctx->uniformLocation(Citro3D_Context::U_UV_SWAP) >= 0)
		C3D_FVUnifSet(GPU_VERTEX_SHADER, m_ctx->uniformLocation(Citro3D_Context::U_UV_SWAP), m_ctx->swapUV ? 0.f : 1.f, m_ctx->swapUV ? 1.f : 0.f, 0.f, 0.f);
	const bool water = combiner == PassCombiner::Water;
	if (m_ctx->uniformLocation(Citro3D_Context::U_REFL_SCALE) >= 0)
		C3D_FVUnifSet(GPU_VERTEX_SHADER, m_ctx->uniformLocation(Citro3D_Context::U_REFL_SCALE), 0.5f, 0.5f, 0.f, 0.f);
	const float4 offset = m_fx->moveUV ? getVector("TEX0_OFFSET") : float4(0.f, 0.f, 0.f, 0.f);
	if (m_ctx->uniformLocation(Citro3D_Context::U_TEX_OFFSET) >= 0)
		C3D_FVUnifSet(GPU_VERTEX_SHADER, m_ctx->uniformLocation(Citro3D_Context::U_TEX_OFFSET), offset.x, offset.y, 0.f, 0.f);
	if (m_ctx->uniformLocation(Citro3D_Context::U_COLOR_MIX) >= 0)
		C3D_FVUnifSet(GPU_VERTEX_SHADER, m_ctx->uniformLocation(Citro3D_Context::U_COLOR_MIX), m_fx->vertexColor ? 1.f : 0.f, m_fx->vertexColor ? 0.f : 1.f, 0.f, 0.f);
	if (m_ctx->uniformLocation(Citro3D_Context::U_PROJECT_REFLECTION) >= 0)
		C3D_BoolUnifSet(GPU_VERTEX_SHADER, m_ctx->uniformLocation(Citro3D_Context::U_PROJECT_REFLECTION), water);

	static const std::string NONE;
	const std::string* units[2] = { &base, &lightmap };
	if (m_ctx->debugMode == 3 && !lightmap.empty()) {
		units[0] = &lightmap;
		units[1] = &NONE;
	}
	(void)r;
	for (int i = 0; i < 2; ++i) {
		if (units[i]->empty()) continue;
		Citro3D_Texture* tex = 0;
		if (m_ctx->debugMode == 1) {
			if (C3D_Tex* white = m_ctx->neutralTexture("WHITE")) C3D_TexBind(i, white);
			continue;
		}
		if (water && i == 0 && *units[i] == "REFLMAP") {
			Citro3D_Texture* refl = dynamic_cast<Citro3D_Texture*>((Texture*)m_ctx->reflectionTexture);
			C3D_Tex* handle = refl && !m_ctx->renderingToTexture() ? refl->projectiveHandle() : 0;
			if (!handle) handle = m_ctx->neutralTexture(*units[i]);
			if (handle) C3D_TexBind(i, handle);
			Citro3D_Texture* ripples = dynamic_cast<Citro3D_Texture*>((Texture*)m_ctx->waterNormal);
			if (m_ctx->waterRipples && ripples && ripples->handle()) C3D_TexBind(1, ripples->handle());
			continue;
		}
		const Value* v = find(units[i]->c_str(), Value::TEX);
		if (v && v->tex)
			tex = dynamic_cast<Citro3D_Texture*>((BaseTexture*)v->tex);
		if (!tex && *units[i] == "REFLMAP" && m_ctx->reflectionTexture)
			tex = dynamic_cast<Citro3D_Texture*>((Texture*)m_ctx->reflectionTexture);
		if (!tex) {
			const std::string key = m_fx->name + "|" + *units[i];
			if (*units[i] != "REFLMAP" && *units[i] != "REFRACMAP" && m_ctx->warnedSamplers.insert(key).second)
				printf("[citro3d] sampler '%s' has no texture in '%s'\n", units[i]->c_str(), baseName(m_fx->name).c_str());
		}
		C3D_Tex* handle = tex ? tex->handle() : 0;
		if (!handle) handle = m_ctx->neutralTexture(*units[i]);
		if (handle) C3D_TexBind(i, handle);
	}
}

void Citro3D_Shader::beginPass(int pass) {
	const u64 started = svcGetSystemTick();
	++m_ctx->passCount;
	const redbound::PassRecipe& r = m_fx->techniques[m_activeTechnique][pass];
	m_recipe = &r;
	if (m_samplersDirty || m_samplerRecipe != &r) {
		m_samplerCombiner = resolveSamplers(r, m_samplerBase, m_samplerLightmap);
		m_samplerRecipe = &r;
		m_samplersDirty = false;
	}
	const std::string& base = m_samplerBase;
	const std::string& lightmap = m_samplerLightmap;
	redbound::PassCombiner combiner = m_samplerCombiner;
	if (m_ctx->debugMode == 3 && !lightmap.empty()) combiner = PassCombiner::Texture;
	++m_ctx->combinerUse[(int)combiner];
	applyStates(r);
	applyCombiner(combiner);
	applyUniforms(r, combiner, base, lightmap);
	m_ctx->passTicks += svcGetSystemTick() - started;
}

void Citro3D_Shader::endPass() { m_recipe = 0; }
void Citro3D_Shader::end() {}

Citro3D_Primitive::Citro3D_Primitive(Citro3D_Context* ctx, PrimType type, const VertexFormat& vf, int vertices, int indices) :
	m_ctx(ctx), m_type(type), m_vertices(0), m_indices(0), m_vertexSlots{ 0, 0, 0 }, m_indexSlots{ 0, 0, 0 }, m_vertexSlot(0), m_indexSlot(0),
	m_vertexFrame(~0u), m_indexFrame(~0u), m_vertexCount(0), m_indexCount(0), m_dirty(true)
{
	memset(m_sortKeys, 0, sizeof(m_sortKeys));
	for (int i = 0; i < SLOTS; ++i) m_indexSlotFrame[i] = ~0u;
	setFormat(vf, vertices, indices);
}

Citro3D_Primitive::~Citro3D_Primitive() {
	if (citro3dShuttingDown) return;
	releaseBuffers();
}

void Citro3D_Primitive::releaseBuffers() {
	for (int i = 0; i < SLOTS; ++i) {
		linearFree(m_vertexSlots[i]);
		linearFree(m_indexSlots[i]);
		m_vertexSlots[i] = 0;
		m_indexSlots[i] = 0;
	}
	m_vertices = 0;
	m_indices = 0;
	m_vertexCount = m_indexCount = 0;
}

bool Citro3D_Primitive::nextVertexBuffer(int count) {
	if (count != m_vertexCount) {
		for (int i = 0; i < SLOTS; ++i) {
			linearFree(m_vertexSlots[i]);
			m_vertexSlots[i] = 0;
		}
		m_vertexSlot = 0;
		m_vertexCount = count;
	} else if (m_vertexFrame == m_ctx->frameIndex) {
		m_vertexSlot = (m_vertexSlot + 1) % SLOTS;
	}
	if (!m_vertexSlots[m_vertexSlot]) m_vertexSlots[m_vertexSlot] = (Vertex*)linearAlloc(sizeof(Vertex) * (size_t)count);
	m_vertices = m_vertexSlots[m_vertexSlot];
	m_vertexFrame = m_ctx->frameIndex;
	if (!m_vertices) m_vertexCount = 0;
	return m_vertices != 0;
}

int Citro3D_Primitive::freeIndexSlot(unsigned frame) const {
	if (m_indexSlotFrame[m_indexSlot] != frame) return m_indexSlot;
	for (int i = 1; i < SLOTS; ++i) {
		const int slot = (m_indexSlot + i) % SLOTS;
		if (m_indexSlotFrame[slot] != frame) return slot;
	}
	return -1;
}

bool Citro3D_Primitive::nextIndexBuffer(int count) {
	for (int i = 0; i < SLOTS; ++i) m_sortKeys[i].valid = false;
	const unsigned frame = m_ctx->frameIndex;
	if (count != m_indexCount) {
		for (int i = 0; i < SLOTS; ++i) {
			linearFree(m_indexSlots[i]);
			m_indexSlots[i] = 0;
			m_indexSlotFrame[i] = ~0u;
		}
		m_indexSlot = 0;
		m_indexCount = count;
	} else {
		const int slot = freeIndexSlot(frame);
		m_indexSlot = slot >= 0 ? slot : (m_indexSlot + 1) % SLOTS;
	}
	if (!m_indexSlots[m_indexSlot]) m_indexSlots[m_indexSlot] = (uint16_t*)linearAlloc(sizeof(uint16_t) * (size_t)count);
	m_indices = m_indexSlots[m_indexSlot];
	m_indexFrame = frame;
	m_indexSlotFrame[m_indexSlot] = frame;
	if (!m_indices) m_indexCount = 0;
	return m_indices != 0;
}

void Citro3D_Primitive::unlock() {
	if (locked() & LOCK_WRITE) m_dirty = true;
	DIPrimitive::unlock();
}

void Citro3D_Primitive::upload() {
	const int n = vertices();
	if (n <= 0) return;
	if (!nextVertexBuffer(n)) return;
	memset(m_vertices, 0, sizeof(Vertex) * (size_t)m_vertexCount);

	lock(LOCK_READ);
	std::vector<float4> tmp((size_t)n);
	const float4 psb = vertexPositionScaleBias();
	const float4 tsb = vertexTextureCoordinateScaleBias();

	getVertexPositions(0, &tmp[0], n);
	for (int i = 0; i < n; ++i) {
		m_vertices[i].position[0] = tmp[i].x * psb.x + psb.y;
		m_vertices[i].position[1] = tmp[i].y * psb.x + psb.z;
		m_vertices[i].position[2] = tmp[i].z * psb.x + psb.w;
		m_vertices[i].color[0] = m_vertices[i].color[1] = m_vertices[i].color[2] = m_vertices[i].color[3] = 1.f;
		m_vertices[i].normal[1] = 1.f;
	}
	if (vertexFormat().hasData(VertexFormat::DT_NORMAL)) {
		getVertexNormals(0, &tmp[0], n);
		for (int i = 0; i < n; ++i) {
			m_vertices[i].normal[0] = tmp[i].x;
			m_vertices[i].normal[1] = tmp[i].y;
			m_vertices[i].normal[2] = tmp[i].z;
		}
	}
	if (vertexFormat().hasData(VertexFormat::DT_DIFFUSE)) {
		getVertexDiffuseColors(0, &tmp[0], n);
		for (int i = 0; i < n; ++i) {
			m_vertices[i].color[0] = tmp[i].x;
			m_vertices[i].color[1] = tmp[i].y;
			m_vertices[i].color[2] = tmp[i].z;
			m_vertices[i].color[3] = tmp[i].w;
		}
	}
	const bool hasTex0 = vertexFormat().hasData(VertexFormat::DT_TEX0);
	if (hasTex0) {
		getVertexTextureCoordinates(0, 0, &tmp[0], n);
		for (int i = 0; i < n; ++i) {
			m_vertices[i].texCoord0[0] = tmp[i].x * tsb.x + tsb.y;
			m_vertices[i].texCoord0[1] = tmp[i].y * tsb.x + tsb.z;
			m_vertices[i].texCoord1[0] = m_vertices[i].texCoord0[0];
			m_vertices[i].texCoord1[1] = m_vertices[i].texCoord0[1];
		}
	}
	if (vertexFormat().hasData(VertexFormat::DT_TEX1)) {
		getVertexTextureCoordinates(0, 1, &tmp[0], n);
		for (int i = 0; i < n; ++i) {
			m_vertices[i].texCoord1[0] = tmp[i].x * tsb.x + tsb.y;
			m_vertices[i].texCoord1[1] = tmp[i].y * tsb.x + tsb.z;
		}
	}

	if (indices() > 0) {
		if (nextIndexBuffer(indices())) {
			uint16_t* idx = 0;
			int isize = 0;
			getIndexDataPtr(&idx, &isize);
			memcpy(m_indices, idx, sizeof(uint16_t) * (size_t)m_indexCount);
			GSPGPU_FlushDataCache(m_indices, sizeof(uint16_t) * (size_t)m_indexCount);
		}
	}
	GSPGPU_FlushDataCache(m_vertices, sizeof(Vertex) * (size_t)m_vertexCount);
	DIPrimitive::unlock();
	m_dirty = false;
}

void Citro3D_Primitive::sortTriangles() {
	Citro3D_Shader* fx = dynamic_cast<Citro3D_Shader*>((Shader*)m_shader);
	if (!fx || m_indexCount < 3 || !m_indices || m_type != PRIM_TRI) return;
	const Shader::SortType s = fx->sort();
	if (s != Shader::SORT_BACKTOFRONT && s != Shader::SORT_FRONTTOBACK) return;
	const float4 cam = fx->getVector("CAMERAP");
	const float4x4 world = fx->getMatrix("WORLDTM");
	float worldRows[16];
	for (int r = 0; r < 4; ++r)
		for (int c = 0; c < 4; ++c) worldRows[r * 4 + c] = world(r, c);
	const unsigned frame = m_ctx->frameIndex;

	// The order of the triangles only changes when the camera moves noticeably, so a sorted index
	// buffer is kept per slot and reused while the camera stays close to where it was sorted. The
	// reflection pass and the main pass see different cameras and keep a slot each.
	if (m_ctx->sortCache) {
		const float tolerance2 = m_ctx->sortTolerance * m_ctx->sortTolerance;
		for (int i = 0; i < SLOTS; ++i) {
			SortKey& k = m_sortKeys[i];
			if (!k.valid || !m_indexSlots[i] || memcmp(k.world, worldRows, sizeof(worldRows)) != 0) continue;
			const float dx = k.camera[0] - cam.x, dy = k.camera[1] - cam.y, dz = k.camera[2] - cam.z;
			if (dx * dx + dy * dy + dz * dz > tolerance2) continue;
			m_indexSlotFrame[i] = frame;
			m_indexSlot = i;
			m_indices = m_indexSlots[i];
			++m_ctx->sortsReused;
			return;
		}
	}

	// A slot the GPU may still read in this frame cannot be overwritten. Prefer an empty one, then
	// the one used longest ago.
	int slot = -1;
	for (int i = 0; i < SLOTS; ++i) {
		if (m_indexSlotFrame[i] == frame) continue;
		if (slot < 0 || !m_sortKeys[i].valid ||
		    (m_sortKeys[slot].valid && m_indexSlotFrame[i] + 1 < m_indexSlotFrame[slot] + 1)) slot = i;
		if (!m_sortKeys[i].valid) break;
	}
	if (slot < 0) return;
	if (!m_indexSlots[slot]) m_indexSlots[slot] = (uint16_t*)linearAlloc(sizeof(uint16_t) * (size_t)m_indexCount);
	if (!m_indexSlots[slot]) return;

	lock(LOCK_READWRITE);
	if (s == Shader::SORT_BACKTOFRONT) sortBackToFront(float3(cam.x, cam.y, cam.z), world, 0, 0, m_sortBuffer);
	else sortFrontToBack(float3(cam.x, cam.y, cam.z), world, 0, 0, m_sortBuffer);
	uint16_t* idx = 0;
	int isize = 0;
	getIndexDataPtr(&idx, &isize);
	m_indexSlot = slot;
	m_indices = m_indexSlots[slot];
	m_indexFrame = frame;
	m_indexSlotFrame[slot] = frame;
	memcpy(m_indices, idx, sizeof(uint16_t) * (size_t)m_indexCount);
	GSPGPU_FlushDataCache(m_indices, sizeof(uint16_t) * (size_t)m_indexCount);
	DIPrimitive::unlock();

	SortKey& k = m_sortKeys[slot];
	k.valid = true;
	k.camera[0] = cam.x; k.camera[1] = cam.y; k.camera[2] = cam.z;
	memcpy(k.world, worldRows, sizeof(worldRows));
	++m_ctx->sortsDone;
}

void Citro3D_Primitive::render() {
	const u64 started = svcGetSystemTick();
	if (m_dirty) upload();
	const u64 uploaded = svcGetSystemTick();
	m_ctx->uploadTicks += uploaded - started;
	struct DrawTicks {
		Citro3D_Context* ctx;
		u64 started;
		~DrawTicks() { ctx->drawTicks += svcGetSystemTick() - started; }
	} drawTicks{ m_ctx, uploaded };
	if (!m_vertices) return;
	++m_ctx->meshesDrawn;
	if (m_ctx->meshLimit > 0) {
		if (m_ctx->meshesDrawn > m_ctx->meshLimit) return;
		if (m_ctx->meshesDrawn == m_ctx->meshLimit && m_shader) {
			const lang::String& name = m_shader->name();
			snprintf(m_ctx->isolatedMaterial, sizeof(m_ctx->isolatedMaterial), "%s", name.c_str());
		}
	}
	if (m_ctx->passFilter && m_shader) {
		const Citro3D_Shader* fx = dynamic_cast<Citro3D_Shader*>((Shader*)m_shader);
		const redbound::PassRecipe* r = fx ? fx->currentRecipe() : 0;
		if (r && r->blend != (m_ctx->passFilter == 2)) return;
	}
	const u64 sortStart = svcGetSystemTick();
	sortTriangles();
	m_ctx->sortTicks += svcGetSystemTick() - sortStart;

	C3D_BufInfo* buf = C3D_GetBufInfo();
	BufInfo_Init(buf);
	BufInfo_Add(buf, m_vertices, sizeof(Vertex), 5, 0x43210);

	GPU_Primitive_t mode;
	switch (m_type) {
	case PRIM_TRISTRIP: mode = GPU_TRIANGLE_STRIP; break;
	case PRIM_TRIFAN: mode = GPU_TRIANGLE_FAN; break;
	case PRIM_POINT: case PRIM_SPRITE: case PRIM_LINE: case PRIM_LINESTRIP: return;
	default: mode = GPU_TRIANGLES; break;
	}

	if (m_indexCount > 0 && m_indices) {
		const int ib = indexRangeBegin(), ie = indexRangeEnd();
		if (ie > ib) C3D_DrawElements(mode, ie - ib, C3D_UNSIGNED_SHORT, m_indices + ib);
	} else {
		const int vb = vertexRangeBegin(), ve = vertexRangeEnd();
		if (ve > vb) C3D_DrawArrays(mode, vb, ve - vb);
	}
}

END_NAMESPACE()
