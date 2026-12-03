R"(
// Scene depth for NVIDIA DLSS (DESIGN.md D27): the picked depth surface, point-sampled to the colour input size,
// or a constant when no surface qualifies. The C++ side prepends #version.

layout(local_size_x = 8, local_size_y = 8) in;

layout(set=0, binding=0) uniform sampler2D Depth;     // depth aspect of the picked surface
layout(set=0, binding=1, r32f) uniform writeonly image2D Dest;

layout(push_constant) uniform Params
{
	vec2 scale;           // depth texels per destination texel
	ivec2 depth_size;
	ivec2 size;
	float constant_value;
	int use_constant;
};

void main()
{
	const ivec2 p = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(p, size)))
	{
		return;
	}

	float value = constant_value;
	if (use_constant == 0)
	{
		const ivec2 c = clamp(ivec2((vec2(p) + 0.5) * scale), ivec2(0), depth_size - 1);
		value = texelFetch(Depth, c, 0).r;
	}

	imageStore(Dest, p, vec4(value));
}
)"
