#pragma once

namespace reflectionshaders
{
	inline constexpr char source[] = R"hlsl(
float4 BufferSize : register(c0);              // size, 1 / size
float4 ScreenPositionScaleBias : register(c1);
float4 MinZ_MaxZRatio : register(c2);
float4 InvProjectionScale : register(c3);
float4 RecordedU : register(c4);               // view space to texture coordinates * w of the recorded frame
float4 RecordedV : register(c5);
float4 RecordedW : register(c6);
float4 RecordedX : register(c7);               // view space to the recorded frame's camera-relative world
float4 RecordedY : register(c8);
float4 RecordedZ : register(c9);
float4 WorldToViewX : register(c10);
float4 WorldToViewY : register(c11);
float4 WorldToViewZ : register(c12);
float4 RecordedBounds : register(c13);         // texture coordinates of the recorded view: min, max

sampler2D SceneColorTexture : register(s0);    // a: encoded depth
sampler2D SurfaceTexture : register(s1);       // world reflection vector * (1 + mip level), depth or 0

#define ROUGHNESS_LIMIT 0.45

// Adds the recorded surfaces to the game's buffer of reflective ones: view space normal encoded
// to 0..1, and 0.5 + 0.5 * roughness.
float4 NormalPixel(float2 Pixel : VPOS) : COLOR0
{
	float2 UV = (Pixel + 0.5) * BufferSize.zw;
	float Encoded = tex2Dlod(SceneColorTexture, float4(UV, 0.0, 0.0)).a - (1.0 - MinZ_MaxZRatio.y);
	// Sky never wrote a depth.
	float SceneDepth = abs(Encoded) > 1e-7 ? -MinZ_MaxZRatio.x / Encoded : 0.0;
	float2 ClipXY = (UV - ScreenPositionScaleBias.wz) / ScreenPositionScaleBias.xy;
	float4 P = float4(ClipXY * SceneDepth * InvProjectionScale.xy, SceneDepth, 1.0);

	float RecordedDepth = dot(P, RecordedW);
	float2 RecordedUV = float2(dot(P, RecordedU), dot(P, RecordedV)) / max(RecordedDepth, 0.001);
	float4 Surface = tex2Dlod(SurfaceTexture, float4(RecordedUV, 0.0, 0.0));
	float Length = length(Surface.xyz);
	float Roughness = pow(max(Length - 1.0, 0.0) * 0.1, 0.8);
	bool Inside = all(RecordedUV >= RecordedBounds.xy) && all(RecordedUV <= RecordedBounds.zw);
	// Surfaces that are not reflective leave what was behind them.
	bool Same = Surface.w == 0.0 || abs(Surface.w - RecordedDepth) < max(RecordedDepth * 0.01, 1.0);
	clip(SceneDepth > 0.001 && RecordedDepth > 0.001 && Inside && Same && Length > 0.5 && Roughness < ROUGHNESS_LIMIT ? 1.0 : -1.0);

	float3 Incident = normalize(float3(dot(P, RecordedX), dot(P, RecordedY), dot(P, RecordedZ)));
	float3 WorldNormal = Surface.xyz / max(Length, 0.0001) - Incident;
	float3 Normal = normalize(float3(dot(WorldNormal, WorldToViewX.xyz), dot(WorldNormal, WorldToViewY.xyz), dot(WorldNormal, WorldToViewZ.xyz)) + float3(0.0, 0.0, -1e-5));
	return float4(Normal * 0.5 + 0.5, 0.5 + 0.5 * Roughness);
}

float4 SmoothSettings : register(c4);          // pixels per squared roughness, widest, distance of the taps to them
sampler2D GameNormalTexture : register(s1);    // the game's buffer that NormalPixel adds to
sampler2D TracedTexture : register(s2);        // color, confidence

float3 ViewPosition(float2 UV)
{
	float Encoded = tex2Dlod(SceneColorTexture, float4(UV, 0.0, 0.0)).a - (1.0 - MinZ_MaxZRatio.y);
	float SceneDepth = abs(Encoded) > 1e-7 ? -MinZ_MaxZRatio.x / Encoded : 0.0;
	return float3((UV - ScreenPositionScaleBias.wz) / ScreenPositionScaleBias.xy * SceneDepth * InvProjectionScale.xy, SceneDepth);
}

// Averages the scattered rays of neighboring pixels on the same surface. One of two passes, whose
// taps are close together first and then far apart.
float4 SmoothPixel(float2 Pixel : VPOS) : COLOR0
{
	float2 UV = (Pixel + 0.5) * BufferSize.zw;
	float4 Center = tex2Dlod(TracedTexture, float4(UV, 0.0, 0.0));
	float4 Surface = tex2Dlod(GameNormalTexture, float4(UV, 0.0, 0.0));
	float Roughness = Surface.a * 2.0 - 1.0;
	float Distance = min(Roughness * Roughness * SmoothSettings.x, SmoothSettings.y) * SmoothSettings.z;
	float4 Color = Center;
	[branch] if (Surface.a >= 0.5 && Distance >= 0.25)
	{
		// Taps between pixels would all fall on the same ones.
		Distance = max(Distance, 1.0);
		float3 P = ViewPosition(UV);
		float3 N = normalize(Surface.xyz * 2.0 - 1.0);
		float InvTolerance = 1.0 / max(P.z * 0.01, 2.0);
		float3 Sum = 0.0;
		float SumWeight = 0.0;
		float Confidence = 0.0;
		float Total = 0.0;
		[unroll] for (int Y = -2; Y <= 2; ++Y)
		{
			[unroll] for (int X = -2; X <= 2; ++X)
			{
				float2 TapUV = UV + float2(X, Y) * Distance * BufferSize.zw;
				float4 Tap = max(tex2Dlod(TracedTexture, float4(TapUV, 0.0, 0.0)), 0.0);
				float4 TapSurface = tex2Dlod(GameNormalTexture, float4(TapUV, 0.0, 0.0));
				float Weight = exp(-0.4 * (X * X + Y * Y));
				Weight *= TapSurface.a >= 0.5 ? 1.0 : 0.0;
				Weight *= saturate(dot(TapSurface.xyz * 2.0 - 1.0, N) * 4.0 - 3.0);
				Weight *= saturate(2.0 - abs(dot(ViewPosition(TapUV) - P, N)) * InvTolerance);
				Weight *= all(TapUV > 0.0) && all(TapUV < 1.0) ? 1.0 : 0.0;
				Total += Weight;
				Confidence += Tap.a * Weight;
				// Single bright hits would otherwise outweigh everything around them.
				float ColorWeight = Tap.a * Weight / (1.0 + dot(Tap.rgb, float3(0.3, 0.6, 0.1)));
				Sum += Tap.rgb * ColorWeight;
				SumWeight += ColorWeight;
			}
		}
		Color = Total > 0.001 ? float4(Sum / max(SumWeight, 1e-6), Confidence / Total) : Center;
	}
	return Color;
}

sampler2D RecordedColorTexture : register(s1); // scene color of the recorded frame
sampler2D DepthTexture : register(s2);         // the depth buffer, or with SURFACE_DEPTH the same as SurfaceTexture

// Scene color as it would be now: the depth of this frame, and the colors of the recorded one
// where they have moved to.
float4 CurrentScenePixel(float2 Pixel : VPOS) : COLOR0
{
	float2 UV = (Pixel + 0.5) * BufferSize.zw;
#if SURFACE_DEPTH
	float Depth = tex2Dlod(DepthTexture, float4(UV, 0.0, 0.0)).a;
	float Alpha = Depth > 0.0 ? 1.0 - MinZ_MaxZRatio.y - MinZ_MaxZRatio.x / Depth : tex2Dlod(SceneColorTexture, float4(UV, 0.0, 0.0)).a;
#else
	float Alpha = 1.0 - tex2Dlod(DepthTexture, float4(UV, 0.0, 0.0)).r;
#endif
	float Encoded = Alpha - (1.0 - MinZ_MaxZRatio.y);
	float SceneDepth = min(Encoded > 1e-7 ? -MinZ_MaxZRatio.x / Encoded : 1e6, 1e6);
	float2 ClipXY = (UV - ScreenPositionScaleBias.wz) / ScreenPositionScaleBias.xy;
	float4 P = float4(ClipXY * SceneDepth * InvProjectionScale.xy, SceneDepth, 1.0);
	float RecordedDepth = dot(P, RecordedW);
	float2 RecordedUV = RecordedDepth > 0.001 ? float2(dot(P, RecordedU), dot(P, RecordedV)) / RecordedDepth : UV;
	RecordedUV = clamp(RecordedUV, RecordedBounds.xy + 0.5 * BufferSize.zw, RecordedBounds.zw - 0.5 * BufferSize.zw);
	// Some of the game's materials output negative colors.
	return float4(clamp(tex2Dlod(RecordedColorTexture, float4(RecordedUV, 0.0, 0.0)).rgb, 0.0, 64.0), Alpha);
}

// The greatest 1 / depth in tiles of 8 by 8 pixels. BufferSize.zw: 1 / size of the scene.
float4 FirstTilePixel(float2 Pixel : VPOS) : COLOR0
{
	float4 Nearest = -1.0;
	[unroll] for (int Y = 0; Y < 8; ++Y)
	{
		[unroll] for (int X = 0; X < 8; X += 4)
		{
			float2 Corner = Pixel * 8.0 + float2(X, Y) + 0.5;
			float4 Encoded = float4(
				tex2Dlod(SceneColorTexture, float4(Corner * BufferSize.zw, 0.0, 0.0)).a,
				tex2Dlod(SceneColorTexture, float4((Corner + float2(1.0, 0.0)) * BufferSize.zw, 0.0, 0.0)).a,
				tex2Dlod(SceneColorTexture, float4((Corner + float2(2.0, 0.0)) * BufferSize.zw, 0.0, 0.0)).a,
				tex2Dlod(SceneColorTexture, float4((Corner + float2(3.0, 0.0)) * BufferSize.zw, 0.0, 0.0)).a);
			Nearest = max(Nearest, (Encoded - (1.0 - MinZ_MaxZRatio.y)) / -MinZ_MaxZRatio.x);
		}
	}
	return max(max(Nearest.x, Nearest.y), max(Nearest.z, Nearest.w));
}

// Tiles twice as large. BufferSize.zw: 1 / size of the smaller ones' texture.
float4 NextTilePixel(float2 Pixel : VPOS) : COLOR0
{
	float2 Corner = Pixel * 2.0 + 0.5;
	float4 Tiles = float4(
		tex2Dlod(SceneColorTexture, float4(Corner * BufferSize.zw, 0.0, 0.0)).r,
		tex2Dlod(SceneColorTexture, float4((Corner + float2(1.0, 0.0)) * BufferSize.zw, 0.0, 0.0)).r,
		tex2Dlod(SceneColorTexture, float4((Corner + float2(0.0, 1.0)) * BufferSize.zw, 0.0, 0.0)).r,
		tex2Dlod(SceneColorTexture, float4((Corner + float2(1.0, 1.0)) * BufferSize.zw, 0.0, 0.0)).r);
	return max(max(Tiles.x, Tiles.y), max(Tiles.z, Tiles.w));
}
)hlsl";
}
