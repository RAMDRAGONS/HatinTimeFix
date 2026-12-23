#pragma once

// Depth of field that gathers a fixed number of samples per pixel, after "Next Generation Post
// Processing in Call of Duty: Advanced Warfare" (Jimenez 2014). What is behind the focused
// distance and what is in front of it end up in separate layers, as the game's last pass wants.
namespace dofshaders
{
	inline constexpr char source[] = R"hlsl(
float4 BufferSize : register(c0);  // of the half size picture: size, 1 / size
float4 FocusParams : register(c1); // focused distance, 1 / distance to full blur, falloff exponent, least blur
float4 BlurParams : register(c2);  // most blur in front and behind, radius in pixels of full blur
float4 ViewBounds : register(c3);  // texture coordinates of this view: min, max
float4 TileSize : register(c4);    // 1 / size of the tiles, 1 / size of the texture being reduced
float4 GatherParams : register(c5); // most rings, layer weight, debug

sampler2D SceneTexture : register(s0); // color, view-space depth with a flag in its sign
sampler2D BlurTexture : register(s1);  // color, radius: negative in front of the focused distance
sampler2D TileTexture : register(s2);  // largest radius in front and behind
sampler2D LayerTexture : register(s3);

#define TILE 16.0
#define MAX_RINGS 6
#define COLOR_LEVELS 3
// Radius below which a pixel counts as in focus.
#define SHARP 0.5

#define PI 3.1415926535897932384626433832795

// Brighter would overflow the layers.
#define BRIGHTEST 16000.0

float2 PixelToUV(float2 Pixel)
{
	return (Pixel + 0.5) * BufferSize.zw;
}

float4 RadiusPixel(float2 Pixel : VPOS) : COLOR0
{
	float4 Scene = tex2Dlod(SceneTexture, float4(PixelToUV(Pixel), 0.0, 0.0));
	float Distance = abs(Scene.a) - FocusParams.x;
	float Most = Distance < 0.0 ? BlurParams.x : BlurParams.y;
	float Blur = pow(max(saturate(abs(Distance) * FocusParams.y), 1e-6), FocusParams.z);
	Blur = max(min(Blur, Most), FocusParams.w) * BlurParams.z;
	return float4(min(Scene.rgb, BRIGHTEST), Distance < 0.0 ? -Blur : Blur);
}

// Follows the blurriest of the four, so nothing sharp is mixed into it.
float4 DownsamplePixel(float2 Pixel : VPOS) : COLOR0
{
	float2 UV = (Pixel * 2.0 + 0.5) * TileSize.zw;
	float4 Samples[4];
	Samples[0] = tex2Dlod(BlurTexture, float4(UV, 0.0, 0.0));
	Samples[1] = tex2Dlod(BlurTexture, float4(UV + float2(TileSize.z, 0.0), 0.0, 0.0));
	Samples[2] = tex2Dlod(BlurTexture, float4(UV + float2(0.0, TileSize.w), 0.0, 0.0));
	Samples[3] = tex2Dlod(BlurTexture, float4(UV + TileSize.zw, 0.0, 0.0));
	float Radius = Samples[0].a;
	int i;
	for (i = 1; i < 4; ++i)
	{
		Radius = abs(Samples[i].a) > abs(Radius) ? Samples[i].a : Radius;
	}
	float4 Sum = 0.0;
	for (i = 0; i < 4; ++i)
	{
		Sum += float4(Samples[i].rgb, 1.0) * saturate(1.0 - abs(Samples[i].a - Radius) / max(abs(Radius) * 0.5, 1.0));
	}
	return float4(Sum.rgb / Sum.a, Radius);
}

// Each of two rounds reduces 4x4 pixels to one.
float4 TilePixel(float2 Pixel : VPOS) : COLOR0
{
	float2 Largest = 0.0;
	for (int y = 0; y < 4; ++y)
	{
		for (int x = 0; x < 4; ++x)
		{
			float4 UV = float4((Pixel * 4.0 + float2(x, y) + 0.5) * TileSize.zw, 0.0, 0.0);
#if FIRST_ROUND
			float Radius = tex2Dlod(BlurTexture, UV).a;
			Largest = max(Largest, float2(-Radius, Radius));
#else
			Largest = max(Largest, tex2Dlod(TileTexture, UV).rg);
#endif
		}
	}
	return float4(Largest, 0.0, 0.0);
}

// Adds what neighboring tiles blur into this one.
float4 SpreadPixel(float2 Pixel : VPOS) : COLOR0
{
	float2 Largest = 0.0;
	for (int y = -2; y <= 2; ++y)
	{
		for (int x = -2; x <= 2; ++x)
		{
			float2 Radius = tex2Dlod(TileTexture, float4((Pixel + float2(x, y) + 0.5) * TileSize.xy, 0.0, 0.0)).rg;
			float Gap = (max(abs(x), abs(y)) - 1.0) * TILE;
			Largest = max(Largest, Radius > Gap ? Radius : 0.0);
		}
	}
	return float4(Largest, 0.0, 0.0);
}

float2 TileRadius(float2 Pixel)
{
	return tex2Dlod(TileTexture, float4((floor(Pixel / TILE) + 0.5) * TileSize.xy, 0.0, 0.0)).rg;
}

// The radius to search for blur that reaches this pixel. Behind something sharp or in front, the
// background layer continues what is around it.
float SearchRadius(float2 Pixel, float Center)
{
	float2 Around = TileRadius(Pixel);
#if IN_FRONT
	return Around.x;
#else
	return abs(Center) > SHARP ? abs(Center) : Around.y;
#endif
}

float RingCount(float Radius)
{
	return clamp(ceil(Radius / 1.25), 1.0, GatherParams.x);
}

// How much of a sample's light arrives at a distance from it. Shares of a disc's light over the
// rings add up to 1, whatever its size and the spacing are.
float SampleWeight(float Radius, float Center, float Distance, float Spacing)
{
#if IN_FRONT
	Radius = -Radius;
	float Visible = saturate(Radius - SHARP);
#else
	if (Center < -SHARP)
	{
		// The layer in front lets what is behind it through at its edges, sharp things too.
		return saturate(2.0 - 3.0 * Radius / Center) * saturate(1.1 + Distance / Center);
	}
	// Something blurrier behind does not cover this pixel's edges.
	Radius = Center > 0.0 ? min(Radius, Center) : Radius;
	float Visible = Radius > 0.0;
#endif
	float Reach = max(Radius, 0.0) / Spacing + 0.5;
	float Rings = floor(Reach);
	float Samples = max(1.0, 1.0 + 4.0 * Rings * (Rings - 1.0) + 8.0 * Rings * (Reach - Rings));
	return Visible * (Distance > 0.0 ? saturate(Reach - Distance / Spacing) : 1.0) / Samples;
}

float4 GatherPixel(float2 Pixel : VPOS) : COLOR0
{
	float2 UV = PixelToUV(Pixel);
	float4 Center = tex2Dlod(BlurTexture, float4(UV, 0.0, 0.0));
	float Radius = SearchRadius(Pixel, Center.a);
	float4 Result = 0.0;
	[branch]
	if (Radius > SHARP)
	{
		float Rings = RingCount(Radius);
		float Spacing = Radius / Rings;
		float Level = clamp(log2(Spacing) - 0.25, 0.0, COLOR_LEVELS - 1.0);
		// Interleaved gradient noise, from the same presentation.
		float Turn = frac(52.9829189 * frac(dot(Pixel, float2(0.06711056, 0.00583715))));
		float4 Sum = float4(Center.rgb, 1.0) * SampleWeight(Center.a, Center.a, 0.0, Spacing);
		[loop]
		for (int Ring = 1; Ring <= MAX_RINGS; ++Ring)
		{
			if (Ring > Rings)
			{
				break;
			}
			float Distance = Ring * Spacing;
			float Angle = PI * 0.25 / Ring;
			float2 Rotation;
			sincos(Angle, Rotation.y, Rotation.x);
			float2 Direction;
			sincos(Angle * Turn, Direction.y, Direction.x);
			[loop]
			for (int i = 0; i < 2 * MAX_RINGS; ++i)
			{
				if (i >= 2 * Ring)
				{
					break;
				}
				float2 Offsets[4] = { Direction, float2(-Direction.y, Direction.x), -Direction, float2(Direction.y, -Direction.x) };
				[unroll]
				for (int Quarter = 0; Quarter < 4; ++Quarter)
				{
					float2 SampleUV = clamp(UV + Offsets[Quarter] * Distance * BufferSize.zw, ViewBounds.xy, ViewBounds.zw);
					float4 Sample = tex2Dlod(BlurTexture, float4(SampleUV, 0.0, Level));
					Sum += float4(Sample.rgb, 1.0) * SampleWeight(Sample.a, Center.a, Distance, Spacing);
				}
				Direction = float2(Direction.x * Rotation.x - Direction.y * Rotation.y, Direction.x * Rotation.y + Direction.y * Rotation.x);
			}
		}
		if (Sum.a > 1e-5)
		{
#if IN_FRONT
			float Coverage = saturate(Sum.a);
#else
			// Next to something sharp the background only continues for the few pixels that its edges
			// need, or it would tint what is almost in focus.
			float Coverage = abs(Center.a) > SHARP ? 1.0 : saturate(Sum.a * 4.0 - 1.0);
#endif
			Result = float4(Sum.rgb / Sum.a, 1.0) * Coverage;
		}
	}
#if !IN_FRONT
	else if (Center.a > 0.0)
	{
		Result = float4(Center.rgb, 1.0);
	}
#endif
	return Result;
}

// Evens out the turned rings and writes a layer: color times weight, weight.
float4 LayerPixel(float2 Pixel : VPOS) : COLOR0
{
#if !IN_FRONT
	Pixel.x -= BufferSize.x;
#endif
	float2 UV = PixelToUV(Pixel);
	float Radius = SearchRadius(Pixel, tex2Dlod(BlurTexture, float4(UV, 0.0, 0.0)).a);
	float4 Sum = tex2Dlod(LayerTexture, float4(UV, 0.0, 0.0));
	[branch]
	if (Radius > SHARP)
	{
		float Width = min(Radius / RingCount(Radius) * 0.5, 2.0) * saturate(Radius - SHARP);
		float2 Offsets[4] = { float2(1.0, 0.4), float2(-0.4, 1.0), float2(0.6, -0.6), float2(1.3, 1.3) };
		[unroll]
		for (int i = 0; i < 4; ++i)
		{
			float2 Offset = Offsets[i] * Width * BufferSize.zw;
			Sum += tex2Dlod(LayerTexture, float4(clamp(UV + Offset, ViewBounds.xy, ViewBounds.zw), 0.0, 0.0));
			Sum += tex2Dlod(LayerTexture, float4(clamp(UV - Offset, ViewBounds.xy, ViewBounds.zw), 0.0, 0.0));
		}
		Sum /= 9.0;
	}
#if !IN_FRONT
	Sum *= saturate(Sum.a * 2.0) / max(Sum.a, 1e-4);
#endif
	Sum.rgb *= GatherParams.z > 0.0 ? (IN_FRONT ? float3(0.3, 1.0, 0.3) : float3(0.3, 0.3, 1.0)) : 1.0;
	return Sum * GatherParams.y;
}
)hlsl";
}
