R"(
// Image-space motion estimation for NVIDIA DLSS (DESIGN.md D27).
// The C++ side prepends #version and exactly one PASS_* define.
// A motion vector points from a pixel of the current frame to where that content was in the previous frame,
// in pixels: previous(p + mv) ~ current(p).

layout(local_size_x = 8, local_size_y = 8) in;

const vec3 luma_weights = vec3(0.2126, 0.7152, 0.0722);

#if defined(PASS_LUMA) || defined(PASS_REDUCE)

// Box-filtered reduction. PASS_LUMA reads the colour image, PASS_REDUCE one pyramid level.
layout(set=0, binding=0) uniform sampler2D Source;   // bilinear, clamped
layout(set=0, binding=1, r32f) uniform writeonly image2D Dest;

layout(push_constant) uniform Params
{
	vec2 origin;          // source texels
	vec2 footprint;       // source texels covered by one destination texel
	vec2 inv_source_size;
	ivec2 dest_size;
};

void main()
{
	const ivec2 p = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(p, dest_size)))
	{
		return;
	}

	// Four bilinear taps a quarter footprint from the centre: an exact 2x2 box for a footprint of 2,
	// close to a box filter for larger ones.
	const vec2 centre = origin + (vec2(p) + 0.5) * footprint;
	const vec2 q = footprint * 0.25;
	const vec4 s = 0.25 * (
		texture(Source, (centre + vec2(-q.x, -q.y)) * inv_source_size) +
		texture(Source, (centre + vec2( q.x, -q.y)) * inv_source_size) +
		texture(Source, (centre + vec2(-q.x,  q.y)) * inv_source_size) +
		texture(Source, (centre + vec2( q.x,  q.y)) * inv_source_size));

#if defined(PASS_LUMA)
	const float value = dot(s.rgb, luma_weights);
#else
	const float value = s.r;
#endif
	imageStore(Dest, p, vec4(value));
}

#elif defined(PASS_SEARCH)

// Block matching at one pyramid level, guided by the coarser level or by the previous frame.
layout(set=0, binding=0) uniform sampler2D Current;   // luma, this level
layout(set=0, binding=1) uniform sampler2D Previous;  // luma, this level, previous frame
layout(set=0, binding=2) uniform sampler2D Guide;     // flow (xy = vector), only read when flags & 1
layout(set=0, binding=3, rgba16f) uniform writeonly image2D Dest;

layout(push_constant) uniform Params
{
	ivec2 size;
	ivec2 guide_size;
	vec2 guide_scale;     // converts guide vectors to pixels of this level
	int radius;           // exhaustive search radius around the zero vector
	int flags;            // 1: guide is valid, 2: sub-pixel refinement, 4: the guide only adds candidates
	float lambda;         // cost per pixel of distance from the guide vector
	float zero_bias;      // relative discount on the cost of the zero vector
};

#define BLOCK 2
#define TAPS ((2 * BLOCK + 1) * (2 * BLOCK + 1))

// Below this the block matches exactly (half an 8-bit step per tap)
const float exact_match = float(TAPS) * 0.5 / 255.;

ivec2 p;
float cur_patch[TAPS];
float cur_mean;

float fetch(sampler2D s, ivec2 c)
{
	return texelFetch(s, clamp(c, ivec2(0), size - 1), 0).r;
}

float match_cost(ivec2 d)
{
	float v[TAPS];
	float m = 0.;
	int i = 0;
	for (int y = -BLOCK; y <= BLOCK; ++y)
	{
		for (int x = -BLOCK; x <= BLOCK; ++x, ++i)
		{
			v[i] = fetch(Previous, p + d + ivec2(x, y));
			m += v[i];
		}
	}
	m /= float(TAPS);

	// Zero-mean differences tolerate fades and flicker; the mean term keeps a preference for equal brightness.
	float s = 0.;
	for (i = 0; i < TAPS; ++i)
	{
		s += abs((cur_patch[i] - cur_mean) - (v[i] - m));
	}
	return s + 0.25 * float(TAPS) * abs(cur_mean - m);
}

float distance_cost(vec2 d, vec2 guide)
{
	const vec2 e = abs(d - guide);
	return lambda * (e.x + e.y);
}

float subpixel(float a, float b, float c)
{
	// Equiangular line fit through (-1, a), (0, b), (1, c). On absolute-difference costs it has a lower mean
	// error than a parabola fit, which pulls towards the integer vector.
	const float den = 2. * (max(a, c) - b);
	return den > 1e-6 ? clamp((a - c) / den, -0.5, 0.5) : 0.;
}

void main()
{
	p = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(p, size)))
	{
		return;
	}

	cur_mean = 0.;
	int i = 0;
	for (int y = -BLOCK; y <= BLOCK; ++y)
	{
		for (int x = -BLOCK; x <= BLOCK; ++x, ++i)
		{
			cur_patch[i] = fetch(Current, p + ivec2(x, y));
			cur_mean += cur_patch[i];
		}
	}
	cur_mean /= float(TAPS);

	// The coarse-to-fine guide also anchors the distance penalty. The previous frame's flow (flag 4) only adds
	// candidates: where an object moved, it holds the vectors of whatever was there before.
	const bool has_guide = (flags & 1) != 0;
	ivec2 g = ivec2(0);
	vec2 guide = vec2(0.);
	if (has_guide)
	{
		g = clamp(ivec2((vec2(p) + 0.5) * vec2(guide_size) / vec2(size)), ivec2(0), guide_size - 1);
		if ((flags & 4) == 0)
		{
			guide = texelFetch(Guide, g, 0).xy * guide_scale;
		}
	}

	// Candidates: zero, then the guide vectors at and around this position
	ivec2 best = ivec2(0);
	float best_cost = match_cost(ivec2(0)) * (1. - zero_bias) + distance_cost(vec2(0.), guide);

	if (has_guide)
	{
		for (int k = 0; k < 9; ++k)
		{
			const ivec2 gk = clamp(g + ivec2(k % 3 - 1, k / 3 - 1), ivec2(0), guide_size - 1);
			const ivec2 d = ivec2(round(texelFetch(Guide, gk, 0).xy * guide_scale));
			if (d == ivec2(0))
			{
				continue;
			}

			const float c = match_cost(d) + distance_cost(vec2(d), guide);
			if (c < best_cost)
			{
				best_cost = c;
				best = d;
			}
		}
	}

	// Exhaustive search around zero (coarsest level only), independent of the candidates, so a wrong guide
	// cannot hide a large motion
	for (int y = -radius; y <= radius; ++y)
	{
		for (int x = -radius; x <= radius; ++x)
		{
			const ivec2 d = ivec2(x, y);
			if (d == ivec2(0))
			{
				continue;
			}

			const float c = match_cost(d) + distance_cost(vec2(d), guide);
			if (c < best_cost)
			{
				best_cost = c;
				best = d;
			}
		}
	}

	// One-pixel refinement around the best vector
	const ivec2 centre = best;
	for (int y = -1; y <= 1; ++y)
	{
		for (int x = -1; x <= 1; ++x)
		{
			const ivec2 d = centre + ivec2(x, y);
			if ((x == 0 && y == 0) || all(lessThanEqual(abs(d), ivec2(radius))))
			{
				continue;
			}

			const float c = match_cost(d) + distance_cost(vec2(d), guide);
			if (c < best_cost)
			{
				best_cost = c;
				best = d;
			}
		}
	}

	vec2 result = vec2(best);
	const float c0 = match_cost(best);
	if ((flags & 2) != 0 && c0 > exact_match)
	{
		// An exact match stays on the integer vector: static content must get exactly zero
		result.x += subpixel(match_cost(best - ivec2(1, 0)), c0, match_cost(best + ivec2(1, 0)));
		result.y += subpixel(match_cost(best - ivec2(0, 1)), c0, match_cost(best + ivec2(0, 1)));
	}

	imageStore(Dest, p, vec4(result, best_cost / float(TAPS), 0.));
}

#elif defined(PASS_MEDIAN)

// Component-wise 3x3 median: removes isolated wrong matches
layout(set=0, binding=0) uniform sampler2D Source;
layout(set=0, binding=1, rgba16f) uniform writeonly image2D Dest;

layout(push_constant) uniform Params
{
	ivec2 size;
};

#define SORT2(a, b) { const vec2 t_ = min(a, b); b = max(a, b); a = t_; }

void main()
{
	const ivec2 p = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(p, size)))
	{
		return;
	}

	vec2 v[9];
	int i = 0;
	for (int y = -1; y <= 1; ++y)
	{
		for (int x = -1; x <= 1; ++x, ++i)
		{
			v[i] = texelFetch(Source, clamp(p + ivec2(x, y), ivec2(0), size - 1), 0).xy;
		}
	}

	// Median of 9 (Paeth / Devillard), applied to both components at once
	SORT2(v[1], v[2]); SORT2(v[4], v[5]); SORT2(v[7], v[8]);
	SORT2(v[0], v[1]); SORT2(v[3], v[4]); SORT2(v[6], v[7]);
	SORT2(v[1], v[2]); SORT2(v[4], v[5]); SORT2(v[7], v[8]);
	SORT2(v[0], v[3]); SORT2(v[5], v[8]); SORT2(v[4], v[7]);
	SORT2(v[3], v[6]); SORT2(v[1], v[4]); SORT2(v[2], v[5]);
	SORT2(v[4], v[7]); SORT2(v[4], v[2]); SORT2(v[6], v[4]);
	SORT2(v[4], v[2]);

	imageStore(Dest, p, vec4(v[4], texelFetch(Source, p, 0).z, 0.));
}

#elif defined(PASS_UPSAMPLE)

// Joint bilateral upsampling to the colour input size: the four nearest flow vectors are weighted by
// bilinear position and by how well their block's luma matches this pixel, which keeps object edges.
layout(set=0, binding=0) uniform sampler2D Color;
layout(set=0, binding=1) uniform sampler2D Luma;     // level 0 luma, current frame
layout(set=0, binding=2) uniform sampler2D Flow;     // level 0 flow, filtered
layout(set=0, binding=3, rg16f) uniform writeonly image2D Dest;

layout(push_constant) uniform Params
{
	ivec2 origin;         // region origin in the colour image
	ivec2 size;           // region size = destination size
	ivec2 flow_size;
	vec2 flow_to_pixels;  // region pixels per flow texel
	float range_weight;   // 1 / (2 sigma^2) on luma differences
	int zero_vectors;     // write zero without reading the flow (no history yet, or vectors turned off)
};

void main()
{
	const ivec2 q = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(q, size)))
	{
		return;
	}

	if (zero_vectors != 0)
	{
		imageStore(Dest, q, vec4(0.));
		return;
	}

	const float l = dot(texelFetch(Color, origin + q, 0).rgb, luma_weights);
	const vec2 f = (vec2(q) + 0.5) / flow_to_pixels - 0.5;
	const ivec2 base = ivec2(floor(f));
	const vec2 t = f - vec2(base);

	vec2 sum = vec2(0.);
	float weight_sum = 0.;
	for (int j = 0; j < 2; ++j)
	{
		for (int i = 0; i < 2; ++i)
		{
			const ivec2 c = clamp(base + ivec2(i, j), ivec2(0), flow_size - 1);
			const float wb = (i == 0 ? 1. - t.x : t.x) * (j == 0 ? 1. - t.y : t.y);
			const float dl = texelFetch(Luma, c, 0).r - l;
			const float w = wb * (exp(-dl * dl * range_weight) + 1e-3);
			sum += w * texelFetch(Flow, c, 0).xy;
			weight_sum += w;
		}
	}

	const vec2 mv = weight_sum > 0. ? sum / weight_sum * flow_to_pixels : vec2(0.);
	imageStore(Dest, q, vec4(mv, 0., 0.));
}

#endif
)"
