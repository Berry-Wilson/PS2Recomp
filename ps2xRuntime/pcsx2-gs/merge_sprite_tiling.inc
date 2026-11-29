// ps2x-gs: inserted into PCSX2's GSRendererHW.cpp by CMakeLists.txt in this folder (see there).
//
// Merge sprite replaces a draw of equal-size sprites with one sprite over their bounding box, showing
// the texture's bounding box. That is the same picture only when the sprites cover the box's pixels
// exactly, without gaps or overlaps, and each one shows the part of the texture the big sprite would
// show in its place. Returns whether they do.
//
// Coverage is counted in whole pixels, the way the GS draws a sprite: pixel x is inside when
// x0 <= x < x1 (in 1/16 pixel, after the window offset). Drakengard draws its full-screen effects as
// strips 15.75 pixels wide every 16 pixels: they cover every pixel, but upscaled, the quarter-pixel
// gaps between them show as lines, which is what merging fixes. Its distant enemies in one draw are
// whole pixels apart and must not be merged.
static bool Ps2xSpritesTileBoundingBox(const GSVertex* v, u32 count, int ofx, int ofy)
{
	struct Rect
	{
		s64 x0, y0, x1, y1; // pixels covered: x0 <= x < x1, y0 <= y < y1
		s64 u0, v0;         // texture coordinate at the sprite's top-left edge, 1/16 texel
	};
	// First pixel at or after a position in 1/16 pixel.
	const auto pixel = [](s64 pos16) { return pos16 >= 0 ? (pos16 + 15) / 16 : -((-pos16) / 16); };

	const u32 sprites = count / 2;
	if (sprites < 2)
		return true;

	std::vector<Rect> rects;
	rects.reserve(sprites);
	s64 bx0 = INT64_MAX, by0 = INT64_MAX, bx1 = INT64_MIN, by1 = INT64_MIN;
	s64 bu0 = INT64_MAX, bv0 = INT64_MAX, bu1 = INT64_MIN, bv1 = INT64_MIN;
	s64 area = 0;
	for (u32 i = 0; i + 1 < count; i += 2)
	{
		const GSVertex& a = v[i];
		const GSVertex& b = v[i + 1];
		const s64 dx = s64{b.XYZ.X} - a.XYZ.X;
		const s64 dy = s64{b.XYZ.Y} - a.XYZ.Y;
		const s64 du = s64{b.U} - a.U;
		const s64 dv = s64{b.V} - a.V;
		// A mirrored sprite (texture running the other way) is not part of one big sprite.
		if (dx * du < 0 || dy * dv < 0)
			return false;

		Rect r;
		r.x0 = pixel(std::min<s64>(a.XYZ.X, b.XYZ.X) - ofx);
		r.x1 = pixel(std::max<s64>(a.XYZ.X, b.XYZ.X) - ofx);
		r.y0 = pixel(std::min<s64>(a.XYZ.Y, b.XYZ.Y) - ofy);
		r.y1 = pixel(std::max<s64>(a.XYZ.Y, b.XYZ.Y) - ofy);
		if (r.x0 >= r.x1 || r.y0 >= r.y1)
			return false; // covers no pixel
		r.u0 = std::min(a.U, b.U);
		r.v0 = std::min(a.V, b.V);
		rects.push_back(r);

		area += (r.x1 - r.x0) * (r.y1 - r.y0);
		bx0 = std::min(bx0, r.x0);
		by0 = std::min(by0, r.y0);
		bx1 = std::max(bx1, r.x1);
		by1 = std::max(by1, r.y1);
		bu0 = std::min<s64>(bu0, std::min(a.U, b.U));
		bu1 = std::max<s64>(bu1, std::max(a.U, b.U));
		bv0 = std::min<s64>(bv0, std::min(a.V, b.V));
		bv1 = std::max<s64>(bv1, std::max(a.V, b.V));
	}

	// Gaps: the sprites cover fewer pixels than the box (with no overlaps, checked below).
	const s64 bw = bx1 - bx0;
	const s64 bh = by1 - by0;
	if (area != bw * bh)
		return false;

	// Each sprite's top-left shows what the big sprite shows there, within one texel (16).
	for (const Rect& r : rects)
	{
		if (std::abs((r.u0 - bu0) * bw - (r.x0 - bx0) * (bu1 - bu0)) > 16 * bw)
			return false;
		if (std::abs((r.v0 - bv0) * bh - (r.y0 - by0) * (bv1 - bv0)) > 16 * bh)
			return false;
	}

	// Overlaps would hide a gap of the same area. Drawn in strips or tiles, the sprites only touch.
	if (rects.size() > 1024)
		return false;
	std::sort(rects.begin(), rects.end(), [](const Rect& p, const Rect& q) { return p.x0 < q.x0; });
	for (size_t i = 0; i < rects.size(); i++)
	{
		for (size_t j = i + 1; j < rects.size() && rects[j].x0 < rects[i].x1; j++)
		{
			if (rects[j].y0 < rects[i].y1 && rects[i].y0 < rects[j].y1)
				return false;
		}
	}
	return true;
}

