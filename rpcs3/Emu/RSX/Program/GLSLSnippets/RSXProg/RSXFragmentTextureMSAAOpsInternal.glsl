R"(
vec4 texelFetch2DMS(in _MSAA_SAMPLER_TYPE_ tex, const in ivec2 clamp_bounds, const in vec2 sample_count, const in ivec2 icoords, const in ivec2 offset, const in uint flags)
{
	// The expanded MSAA image is a real texture to the guest. Wrap
	// neighbouring taps at its seam instead of smearing the edge sample.
	ivec2 tap = icoords + offset;
	if ((flags & uint(WRAP_S_MASK)) != 0u)
	{
		if (tap.x < 0) tap.x += clamp_bounds.x + 1;
		else if (tap.x > clamp_bounds.x) tap.x -= clamp_bounds.x + 1;
	}
	if ((flags & uint(WRAP_T_MASK)) != 0u)
	{
		if (tap.y < 0) tap.y += clamp_bounds.y + 1;
		else if (tap.y > clamp_bounds.y) tap.y -= clamp_bounds.y + 1;
	}
	const vec2 resolve_coords = vec2(clamp(tap, ivec2(0), clamp_bounds));
	const vec2 aa_coords = floor(resolve_coords / sample_count);                       // AA coords = real_coords / sample_count
	const vec2 sample_loc = fma(aa_coords, -sample_count, resolve_coords);             // Sample ID = real_coords % sample_count
	const float sample_index = fma(sample_loc.y, sample_count.y, sample_loc.x);

	return texelFetch(tex, ivec2(aa_coords), int(sample_index));
}

vec4 sampleTexture2DMS(in _MSAA_SAMPLER_TYPE_ tex, const in vec2 coords, const in sampler_info tex_params)
{
	const uint flags = tex_params.flags;
	const vec2 scaled_coords = _texcoord_xform(coords, tex_params);
	const vec2 normalized_coords = texture2DMSCoord(scaled_coords, flags);
	const vec2 sample_count = vec2(2., textureSamples(tex) * 0.5);
	const ivec2 image_size = ivec2(textureSize(tex) * sample_count);
	const ivec2 clamp_bounds = image_size - ivec2(1);
	const vec2 texel_coord = normalized_coords * vec2(image_size);
	const ivec2 point_coord = ivec2(floor(texel_coord));

	if (_get_bits(flags, FILTERED_MAG_BIT, 2) == 0)
	{
		return texelFetch2DMS(tex, clamp_bounds, sample_count, point_coord, ivec2(0), flags);
	}

	// Bilinear scaling, with upto 2x2 downscaling with simple weights
	const vec2 uv_step = 1.0 / vec2(image_size);
	// Measure the unsigned footprint before wrapping. Reflections may reverse
	// coordinates, and wrapping can introduce artificial discontinuities.
	const vec2 actual_step = max(abs(dFdx(scaled_coords)), abs(dFdy(scaled_coords)));

	const bvec2 no_filter = lessThan(abs(uv_step - actual_step), vec2(0.000001));
	if (no_filter.x && no_filter.y)
	{
		return texelFetch2DMS(tex, clamp_bounds, sample_count, point_coord, ivec2(0), flags);
	}

	// Linear magnification is centered on texels, not their leading edge.
	// Keep the exact 1:1 path and the existing box minification footprint.
	const vec2 filter_coord = texel_coord - vec2(
		!no_filter.x && actual_step.x < uv_step.x ? 0.5 : 0.0,
		!no_filter.y && actual_step.y < uv_step.y ? 0.5 : 0.0);
	const ivec2 icoords = ivec2(floor(filter_coord));
	const vec4 sample0 = texelFetch2DMS(tex, clamp_bounds, sample_count, icoords, ivec2(0), flags);
	vec4 a, b;
	float factor;
	const vec4 sample2 = texelFetch2DMS(tex, clamp_bounds, sample_count, icoords, ivec2(0, 1), flags);     // Top left

	if (no_filter.x)
	{
		// No scaling, 1:1
		a = sample0;
		b = sample2;
	}
	else
	{
		// Filter required, sample more data
		const vec4 sample1 = texelFetch2DMS(tex, clamp_bounds, sample_count, icoords, ivec2(1, 0), flags);     // Bottom right
		const vec4 sample3 = texelFetch2DMS(tex, clamp_bounds, sample_count, icoords, ivec2(1, 1), flags);     // Top right

		if (actual_step.x > uv_step.x)
		{
		    // Downscale in X, centered
		    const vec3 weights = compute2x2DownsampleWeights(normalized_coords.x, uv_step.x, actual_step.x);

		    const vec4 sample4 = texelFetch2DMS(tex, clamp_bounds, sample_count, icoords, ivec2(2, 0), flags);    // Further bottom right
		    a = fma(sample0, weights.xxxx, sample1 * weights.y) + (sample4 * weights.z);                   // Weighted sum

		    if (!no_filter.y)
		    {
		        const vec4 sample5 = texelFetch2DMS(tex, clamp_bounds, sample_count, icoords, ivec2(2, 1), flags);    // Further top right
		        b = fma(sample2, weights.xxxx, sample3 * weights.y) + (sample5 * weights.z);                   // Weighted sum
		    }
		}
		else if (actual_step.x < uv_step.x)
		{
		    // Upscale in X
		    factor = fract(filter_coord.x);
		    a = mix(sample0, sample1, factor);
		    b = mix(sample2, sample3, factor);
		}
	}

	if (no_filter.y)
	{
		// 1:1 no scale
		return a;
	}
	else if (actual_step.y > uv_step.y)
	{
		// Downscale in Y
		const vec3 weights = compute2x2DownsampleWeights(normalized_coords.y, uv_step.y, actual_step.y);
		// We only have 2 rows computed for performance reasons, so combine rows 1 and 2
		return a * weights.x + b * (weights.y + weights.z);
	}
	else if (actual_step.y < uv_step.y)
	{
		// Upscale in Y
		factor = fract(filter_coord.y);
		return mix(a, b, factor);
	}
}

)"
