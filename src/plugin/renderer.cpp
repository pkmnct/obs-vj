#include "plugin/renderer.hpp"
#include "plugin/module-paths.hpp"

#include <obs-module.h>
#include <graphics/vec2.h>
#include <graphics/vec3.h>

#include <algorithm>

namespace pm::render {

namespace {

gs_effect_t *mappingEffect = nullptr;
gs_eparam_t *imageParam = nullptr;
gs_eparam_t *homographyRows[3] = {};

// One persistent dynamic vertex buffer (position + one UV set) for all
// drawing, instead of creating and destroying a buffer per batch.
constexpr size_t kMaxVertices = 1024;
gs_vertbuffer_t *vertexBuffer = nullptr;

// 0xRRGGBB -> the 0xAABBGGRR packing vec4_from_rgba expects.
uint32_t opaqueRgba(uint32_t rgb)
{
	return 0xFF000000u | ((rgb & 0xFF) << 16) | (rgb & 0xFF00) | ((rgb >> 16) & 0xFF);
}

void setHomography(const Mat3 &h)
{
	for (int row = 0; row < 3; ++row) {
		struct vec3 v;
		vec3_set(&v, (float)h(row, 0), (float)h(row, 1), (float)h(row, 2));
		gs_effect_set_vec3(homographyRows[row], &v);
	}
}

// Uploads and draws vertices (window pixels, optional UVs) from the
// persistent buffer. Must be called inside an effect pass. Unbinds after
// drawing: the D3D11 backend otherwise keeps it as the current buffer and
// OBS's own vertexless draws (e.g. async video conversion) would pick up our
// layout.
void drawVertices(enum gs_draw_mode mode, const Vec2 *positions, const Vec2 *uvs, size_t count)
{
	// Chunk large batches; keep line lists whole by using an even size.
	const size_t chunk = mode == GS_LINES ? kMaxVertices & ~size_t(1) : kMaxVertices;
	for (size_t start = 0; start < count; start += chunk) {
		const size_t n = std::min(chunk, count - start);
		struct gs_vb_data *data = gs_vertexbuffer_get_data(vertexBuffer);
		auto *uvArray = static_cast<struct vec2 *>(data->tvarray[0].array);
		for (size_t i = 0; i < n; ++i) {
			const Vec2 &p = positions[start + i];
			vec3_set(&data->points[i], (float)p.x, (float)p.y, 0.0f);
			const Vec2 uv = uvs ? uvs[start + i] : Vec2{};
			vec2_set(&uvArray[i], (float)uv.x, (float)uv.y);
		}
		gs_vertexbuffer_flush(vertexBuffer);
		gs_load_vertexbuffer(vertexBuffer);
		gs_load_indexbuffer(nullptr);
		gs_draw(mode, 0, (uint32_t)n);
	}
	gs_load_vertexbuffer(nullptr);
}

// Draws a quad given in normalized window coordinates, sampling the surface
// through outputToInput.
void drawMapped(gs_texture_t *surface, const Quad &output, const Mat3 &outputToInput, uint32_t cx, uint32_t cy)
{
	gs_effect_set_texture_srgb(imageParam, surface);
	setHomography(outputToInput);

	Vec2 positions[4], uvs[4];
	int n = 0;
	for (int i : {0, 1, 3, 2}) { // TL, TR, BL, BR as a triangle strip
		uvs[n] = output[i];
		positions[n++] = {output[i].x * cx, output[i].y * cy};
	}
	while (gs_effect_loop(mappingEffect, "Draw")) {
		drawVertices(GS_TRISTRIP, positions, uvs, 4);
	}
}

// Line segments in window pixels, drawn with the solid effect.
void drawLines(const std::vector<Vec2> &segments, uint32_t color)
{
	if (segments.empty()) {
		return;
	}
	gs_effect_t *solid = obs_get_base_effect(OBS_EFFECT_SOLID);
	struct vec4 c;
	vec4_from_rgba(&c, color);
	gs_effect_set_vec4(gs_effect_get_param_by_name(solid, "color"), &c);

	while (gs_effect_loop(solid, "Solid")) {
		drawVertices(GS_LINES, segments.data(), nullptr, segments.size());
	}
}

void appendOutline(std::vector<Vec2> &segments, const Quad &q)
{
	for (size_t i = 0; i < 4; ++i) {
		segments.push_back(q[i]);
		segments.push_back(q[(i + 1) % 4]);
	}
}

Quad toPixels(const Quad &q, double cx, double cy)
{
	Quad r;
	for (size_t i = 0; i < 4; ++i) {
		r[i] = {q[i].x * cx, q[i].y * cy};
	}
	return r;
}

// Outline, diagonals and a 4x4 grid following the slice output quad
// projectively, for aligning physical displays.
void drawTestPattern(const SliceRender &slice, uint32_t cx, uint32_t cy)
{
	// One-pixel lines centered on the window edge are half outside it, and
	// Metal drops them where D3D11 does not. Map the window onto
	// [0.5, size - 0.5] so edge lines land on the outermost pixels.
	Quad px = toPixels(slice.output, cx - 1.0, cy - 1.0);
	for (Vec2 &p : px) {
		p.x += 0.5;
		p.y += 0.5;
	}
	auto squareToQuad = unitSquareToQuad(px);
	if (!squareToQuad) {
		return;
	}

	std::vector<Vec2> grid;
	for (int i = 1; i < 4; ++i) {
		double t = i / 4.0;
		grid.push_back(squareToQuad->apply({t, 0}));
		grid.push_back(squareToQuad->apply({t, 1}));
		grid.push_back(squareToQuad->apply({0, t}));
		grid.push_back(squareToQuad->apply({1, t}));
	}
	drawLines(grid, 0xFF808080);

	std::vector<Vec2> frame;
	appendOutline(frame, px);
	frame.insert(frame.end(), {px[0], px[2], px[1], px[3]});
	drawLines(frame, 0xFFFFFFFF);
}

void drawPreview(gs_texture_t *surface, const OutputRender &output, uint32_t cx, uint32_t cy)
{
	struct obs_video_info ovi;
	if (!obs_get_video_info(&ovi)) {
		return;
	}

	// Letterbox the surface into the window, in normalized window units.
	Quad fit = fitQuad(ovi.base_width, ovi.base_height, cx, cy);
	Quad fitNorm;
	for (size_t i = 0; i < 4; ++i) {
		fitNorm[i] = {fit[i].x / cx, fit[i].y / cy};
	}
	auto windowToSurface = quadToQuad(fitNorm, rectQuad(0, 0, 1, 1));
	if (surface && windowToSurface) {
		drawMapped(surface, fitNorm, *windowToSurface, cx, cy);
	}

	auto surfaceToWindow = unitSquareToQuad(fit);
	if (!surfaceToWindow) {
		return;
	}
	for (const OverlayQuad &o : output.overlay) {
		Quad q;
		for (size_t i = 0; i < 4; ++i) {
			q[i] = surfaceToWindow->apply(o.input[i]);
		}
		std::vector<Vec2> segments;
		appendOutline(segments, q);
		drawLines(segments, opaqueRgba(outputColor(o.colorIndex)));
	}
}

} // namespace

bool init()
{
	const QByteArray path = moduleDataPath("effects/projection.effect").toUtf8();
	if (path.isEmpty()) {
		blog(LOG_ERROR, "[obs-vj] effects/projection.effect not found");
		return false;
	}

	obs_enter_graphics();
	char *errors = nullptr;
	mappingEffect = gs_effect_create_from_file(path.constData(), &errors);

	struct gs_vb_data *data = gs_vbdata_create();
	data->num = kMaxVertices;
	data->points = static_cast<struct vec3 *>(bzalloc(sizeof(struct vec3) * kMaxVertices));
	data->num_tex = 1;
	data->tvarray = static_cast<struct gs_tvertarray *>(bzalloc(sizeof(struct gs_tvertarray)));
	data->tvarray[0].width = 2;
	data->tvarray[0].array = bzalloc(sizeof(struct vec2) * kMaxVertices);
	vertexBuffer = gs_vertexbuffer_create(data, GS_DYNAMIC);
	obs_leave_graphics();

	if (!vertexBuffer) {
		blog(LOG_ERROR, "[obs-vj] failed to create vertex buffer");
		shutdown();
		bfree(errors);
		return false;
	}
	if (!mappingEffect) {
		blog(LOG_ERROR, "[obs-vj] failed to compile projection.effect: %s", errors ? errors : "");
		bfree(errors);
		shutdown(); // releases the vertex buffer created above
		return false;
	}
	bfree(errors);

	imageParam = gs_effect_get_param_by_name(mappingEffect, "image");
	homographyRows[0] = gs_effect_get_param_by_name(mappingEffect, "h_row0");
	homographyRows[1] = gs_effect_get_param_by_name(mappingEffect, "h_row1");
	homographyRows[2] = gs_effect_get_param_by_name(mappingEffect, "h_row2");
	return true;
}

void shutdown()
{
	if (!mappingEffect && !vertexBuffer) {
		return;
	}
	obs_enter_graphics();
	gs_effect_destroy(mappingEffect);
	gs_vertexbuffer_destroy(vertexBuffer);
	obs_leave_graphics();
	mappingEffect = nullptr;
	vertexBuffer = nullptr;
	imageParam = nullptr;
	homographyRows[0] = homographyRows[1] = homographyRows[2] = nullptr;
}

void drawOutput(const OutputRender &output, uint32_t cx, uint32_t cy)
{
	if (!mappingEffect || !vertexBuffer || cx == 0 || cy == 0) {
		return;
	}

	gs_viewport_push();
	gs_projection_push();
	gs_ortho(0.0f, (float)cx, 0.0f, (float)cy, -100.0f, 100.0f);
	gs_set_viewport(0, 0, cx, cy);

	gs_blend_state_push();
	gs_enable_blending(false);
	const bool previousSrgb = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(true);

	gs_texture_t *surface = obs_get_main_texture();

	if (output.kind == OutputKind::Preview) {
		drawPreview(surface, output, cx, cy);
	} else {
		for (const SliceRender &slice : output.slices) {
			if (output.testPattern) {
				drawTestPattern(slice, cx, cy);
			} else if (surface) {
				drawMapped(surface, slice.output, slice.outputToInput, cx, cy);
			}
		}
	}

	gs_enable_framebuffer_srgb(previousSrgb);
	gs_blend_state_pop();
	gs_projection_pop();
	gs_viewport_pop();
}

} // namespace pm::render
