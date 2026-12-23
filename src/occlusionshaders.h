#pragma once

// Ambient occlusion after XeGTAO, ported to shader model 3:
// https://github.com/GameTechDev/XeGTAO
// Copyright (C) 2016-2021, Intel Corporation. MIT license, see third_party/xegtao/LICENSE.
// THICKNESS_AWARE replaces its horizons with sectors that each sample covers from its front to
// its back, after "Screen Space Indirect Lighting with Visibility Bitmask" (Therrien et al.),
// in floats because shader model 3 has no integers. Bounce light gathers the color of what
// covers each sector, as that paper does.
namespace occlusionshaders
{
	inline constexpr char source[] = R"hlsl(
float4 BufferSize : register(c0);       // size, 1 / size
float4 UVToView : register(c1);         // scale, offset; times depth gives view-space x and y
float4 MinZ_MaxZRatio : register(c2);
float4 ViewBounds : register(c3);       // texture coordinates of this view: min, max
float4 RadiusParams : register(c4);     // radius, falloff scale, falloff offset, view-space size of a pixel at depth 1
float4 SampleParams : register(c5);     // directions, steps, power, thickness of occluders
float4 ApplyParams : register(c6);      // occlusion color, darkest result
float4 SourceSize : register(c7);       // 1 / size of the level read by DownsamplePixel and RadiancePixel
float4 BounceParams : register(c8);     // 1 / half size, strength, most pixels a ray crosses

sampler2D SourceTexture : register(s0);
sampler2D DepthTexture : register(s1);  // view-space depth, five levels
sampler2D OcclusionTexture : register(s2); // occlusion term, packed edges
sampler2D RadianceTexture : register(s3); // half size: color, packed normal
sampler2D BounceTexture : register(s4); // half size: light that arrives, view-space depth

#define SKY_DEPTH 1000000.0
#define DEPTH_LEVELS 5
#define MAX_DIRECTIONS 9
#define MAX_STEPS 8

// Offset from which farther samples read coarser depth, which keeps them in the texture cache.
#define DEPTH_LEVEL_OFFSET 3.3

// Concentrates samples near the pixel, where occlusion has the most detail.
#define SAMPLE_DISTRIBUTION 2.0

// Light also comes from large surfaces farther away.
#define BOUNCE_DISTRIBUTION 1.5

// Below this many pixels the radius has no detail left to show.
#define SMALLEST_RADIUS 2.0

// Brightness at which a surface counts as half reflective, for want of its real color.
#define REFLECTANCE_MIDPOINT 0.25

// Brighter spots would show up as speckles.
#define BRIGHTEST_RADIANCE 8.0

#define PI 3.1415926535897932384626433832795

float2 PixelToUV(float2 Pixel)
{
	return (Pixel + 0.5) * BufferSize.zw;
}

float4 DepthPixel(float2 Pixel : VPOS) : COLOR0
{
	float2 UV = PixelToUV(Pixel);
#if HARDWARE_DEPTH
	float Encoded = MinZ_MaxZRatio.y - tex2Dlod(SourceTexture, float4(UV, 0.0, 0.0)).r;
#else
	float Encoded = tex2Dlod(SourceTexture, float4(UV, 0.0, 0.0)).a - (1.0 - MinZ_MaxZRatio.y);
#endif
	return abs(Encoded) > 1e-7 ? min(-MinZ_MaxZRatio.x / Encoded, SKY_DEPTH) : SKY_DEPTH;
}

// Leans toward the farthest of the four, so thin objects do not grow with distance.
float4 DownsamplePixel(float2 Pixel : VPOS) : COLOR0
{
	float2 UV = (Pixel * 2.0 + 0.5) * SourceSize.xy;
	float4 Depths;
	Depths.x = tex2Dlod(SourceTexture, float4(UV, 0.0, 0.0)).r;
	Depths.y = tex2Dlod(SourceTexture, float4(UV + float2(SourceSize.x, 0.0), 0.0, 0.0)).r;
	Depths.z = tex2Dlod(SourceTexture, float4(UV + float2(0.0, SourceSize.y), 0.0, 0.0)).r;
	Depths.w = tex2Dlod(SourceTexture, float4(UV + SourceSize.xy, 0.0, 0.0)).r;
	float Farthest = max(max(Depths.x, Depths.y), max(Depths.z, Depths.w));
	float4 Weights = saturate((Farthest - Depths) * RadiusParams.y / 0.75 + RadiusParams.z);
	return dot(Weights, Depths) / dot(Weights, 1.0);
}

float SampleDepth(float2 UV, float Level)
{
	return tex2Dlod(DepthTexture, float4(clamp(UV, ViewBounds.xy, ViewBounds.zw), 0.0, Level)).r;
}

float3 ViewPosition(float2 UV, float Depth)
{
	return float3((UV * UVToView.xy + UVToView.zw) * Depth, Depth);
}

float FastACos(float X)
{
	float Y = abs(X);
	float Result = (-0.156583 * Y + PI * 0.5) * sqrt(max(1.0 - Y, 0.0));
	return X >= 0.0 ? Result : PI - Result;
}

// How much each neighbor (left, right, top, bottom) continues this pixel's surface.
float4 CalculateEdges(float Center, float4 Neighbors)
{
	float4 Edges = Neighbors - Center;
	float SlopeX = (Edges.y - Edges.x) * 0.5;
	float SlopeY = (Edges.w - Edges.z) * 0.5;
	float4 Adjusted = Edges + float4(SlopeX, -SlopeX, SlopeY, -SlopeY);
	Edges = min(abs(Edges), abs(Adjusted));
	return saturate(1.25 - Edges / (Center * 0.011));
}

float3 CalculateNormal(float4 Edges, float3 Center, float3 Left, float3 Right, float3 Top, float3 Bottom)
{
	float4 Accepted = saturate(float4(Edges.x * Edges.z, Edges.z * Edges.y, Edges.y * Edges.w, Edges.w * Edges.x) + 0.01);
	Left = normalize(Left - Center);
	Right = normalize(Right - Center);
	Top = normalize(Top - Center);
	Bottom = normalize(Bottom - Center);
	return normalize(Accepted.x * cross(Left, Top) + Accepted.y * cross(Top, Right) + Accepted.z * cross(Right, Bottom) + Accepted.w * cross(Bottom, Left));
}

// Two bits per edge.
float PackEdges(float4 Edges)
{
	return dot(round(saturate(Edges) * 3.0), float4(64.0, 16.0, 4.0, 1.0));
}

float4 UnpackEdges(float Packed)
{
	float4 Shifted = floor((Packed + 0.5) / float4(64.0, 16.0, 4.0, 1.0));
	return (Shifted - 4.0 * floor(Shifted / 4.0)) / 3.0;
}

float SampleHorizon(float2 UV, float Level, float3 Center, float3 ToEye, float LowHorizon)
{
	float3 Delta = ViewPosition(UV, SampleDepth(UV, Level)) - Center;
	float Distance = length(Delta);
	float Weight = saturate(Distance * RadiusParams.y + RadiusParams.z);
	return lerp(LowHorizon, dot(Delta / max(Distance, 0.0001), ToEye), Weight);
}

float4 OcclusionPixel(float2 Pixel : VPOS) : COLOR0
{
	float2 UV = PixelToUV(Pixel);
	float Depth = SampleDepth(UV, 0.0);
	float Visibility = 1.0;
	float4 Edges = 0.0;
	float RadiusPixels = RadiusParams.x / (Depth * RadiusParams.w);
	[branch] if (Depth < SKY_DEPTH && RadiusPixels > SMALLEST_RADIUS)
	{
		float2 StepX = float2(BufferSize.z, 0.0);
		float2 StepY = float2(0.0, BufferSize.w);
		float4 Neighbors = float4(SampleDepth(UV - StepX, 0.0), SampleDepth(UV + StepX, 0.0), SampleDepth(UV - StepY, 0.0), SampleDepth(UV + StepY, 0.0));
		Edges = CalculateEdges(Depth, Neighbors);
		float4 NormalEdges = Edges;
#if !HARDWARE_DEPTH
		// This depth moves in steps many pixels wide, so the slope takes a wider look.
		StepX *= 4.0;
		StepY *= 4.0;
		Neighbors = float4(SampleDepth(UV - StepX, 0.0), SampleDepth(UV + StepX, 0.0), SampleDepth(UV - StepY, 0.0), SampleDepth(UV + StepY, 0.0));
		NormalEdges = CalculateEdges(Depth, Neighbors);
#endif
		float3 Normal = CalculateNormal(NormalEdges, ViewPosition(UV, Depth), ViewPosition(UV - StepX, Neighbors.x), ViewPosition(UV + StepX, Neighbors.y),
			ViewPosition(UV - StepY, Neighbors.z), ViewPosition(UV + StepY, Neighbors.w));

		// Toward the camera by about the depth's error, so flat surfaces do not occlude themselves.
#if HARDWARE_DEPTH
		float3 Center = ViewPosition(UV, Depth * 0.99995);
#else
		float3 Center = ViewPosition(UV, Depth * 0.9992);
#endif
		float3 ToEye = normalize(-Center);

		// A 4x4 pattern: the blur averages exactly one of each.
		float2 Cell = fmod(Pixel, 4.0);
		float CellIndex = fmod(Cell.x + Cell.y, 4.0) * 4.0 + Cell.x;
		float DirectionNoise = (CellIndex + 0.5) / 16.0;
		float StepNoise = frac(CellIndex * 0.6180339887);

		// Anything closer would be the pixel itself.
		float NearestStep = 1.3 / RadiusPixels;
		float Sum = 0.0;
		[loop] for (int Direction = 0; Direction < MAX_DIRECTIONS; ++Direction)
		{
			if (Direction >= SampleParams.x)
			{
				break;
			}
			float SinPhi;
			float CosPhi;
			sincos((Direction + DirectionNoise) / SampleParams.x * PI, SinPhi, CosPhi);
			float2 Omega = float2(CosPhi, -SinPhi) * RadiusPixels;
			float3 DirectionVector = float3(CosPhi, SinPhi, 0.0);
			float3 OrthoDirection = DirectionVector - dot(DirectionVector, ToEye) * ToEye;
			float3 Axis = normalize(cross(OrthoDirection, ToEye));
			float3 ProjectedNormal = Normal - Axis * dot(Normal, Axis);
			float ProjectedLength = max(length(ProjectedNormal), 0.0001);
			float CosNormal = saturate(dot(ProjectedNormal, ToEye) / ProjectedLength);
			float NormalAngle = sign(dot(OrthoDirection, ProjectedNormal)) * FastACos(CosNormal);
			float SinNormal = sin(NormalAngle);
#if THICKNESS_AWARE
			// Four sectors from one side of the surface to the other. Even steps of the cosine, so that
			// samples need no angles. Negative places are left of the view direction.
			float FirstPlace = SinNormal - 1.0;
			float4 Open = 1.0;
			[loop] for (int Step = 0; Step < MAX_STEPS; ++Step)
			{
				if (Step >= SampleParams.y)
				{
					break;
				}
				float Noise = frac(StepNoise + (Direction + Step * SampleParams.y) * 0.6180339887);
				float Along = pow((Step + Noise) / SampleParams.y, SAMPLE_DISTRIBUTION) + NearestStep;
				float2 Offset = Along * Omega;
				float Level = clamp(log2(length(Offset)) - DEPTH_LEVEL_OFFSET, 0.0, DEPTH_LEVELS - 1.0);
				Offset = round(Offset) * BufferSize.zw;
				[unroll] for (int Side = 0; Side < 2; ++Side)
				{
					float Sign = Side == 0 ? 1.0 : -1.0;
					float2 SampleUV = UV + Offset * Sign;
					float3 Front = ViewPosition(SampleUV, SampleDepth(SampleUV, Level)) - Center;
					float Toward = dot(Front, ToEye);
					float Square = dot(Front, Front);
					float2 Lengths = sqrt(max(float2(Square, Square + (SampleParams.w - 2.0 * Toward) * SampleParams.w), 0.0001));
					float Weight = saturate(Lengths.x * RadiusParams.y + RadiusParams.z);
					float2 Cosines = float2(Toward, Toward - SampleParams.w) / Lengths;
					float2 Places = saturate((Sign * (1.0 - Cosines) - FirstPlace) * 0.5) * 4.0;
					float Low = min(Places.x, Places.y);
					float High = max(Places.x, Places.y);
					Open *= 1.0 - (saturate(High - float4(0.0, 1.0, 2.0, 3.0)) - saturate(Low - float4(0.0, 1.0, 2.0, 3.0))) * Weight;
				}
			}
			float4 Middle = FirstPlace + float4(0.25, 0.75, 1.25, 1.75);
			float4 Cosine = 1.0 - abs(Middle);
			float4 Sine = sign(Middle) * sqrt(saturate(1.0 - Cosine * Cosine));
			float4 Received = saturate(Cosine * CosNormal + Sine * SinNormal);
			float Total = CosNormal + NormalAngle * SinNormal;
			Sum += lerp(ProjectedLength, 1.0, 0.05) * Total * dot(Open, Received) / dot(Received, 1.0);
#else
			float LowHorizon0 = -SinNormal;
			float LowHorizon1 = SinNormal;
			float Horizon0 = LowHorizon0;
			float Horizon1 = LowHorizon1;
			[loop] for (int Step = 0; Step < MAX_STEPS; ++Step)
			{
				if (Step >= SampleParams.y)
				{
					break;
				}
				float Noise = frac(StepNoise + (Direction + Step * SampleParams.y) * 0.6180339887);
				float Along = pow((Step + Noise) / SampleParams.y, SAMPLE_DISTRIBUTION) + NearestStep;
				float2 Offset = Along * Omega;
				float Level = clamp(log2(length(Offset)) - DEPTH_LEVEL_OFFSET, 0.0, DEPTH_LEVELS - 1.0);
				Offset = round(Offset) * BufferSize.zw;
				Horizon0 = max(Horizon0, SampleHorizon(UV + Offset, Level, Center, ToEye, LowHorizon0));
				Horizon1 = max(Horizon1, SampleHorizon(UV - Offset, Level, Center, ToEye, LowHorizon1));
			}
			// Counters a slight darkening of steep slopes.
			ProjectedLength = lerp(ProjectedLength, 1.0, 0.05);
			float Angle0 = -FastACos(Horizon1);
			float Angle1 = FastACos(Horizon0);
			float2 Arcs = CosNormal + 2.0 * float2(Angle0, Angle1) * SinNormal - cos(2.0 * float2(Angle0, Angle1) - NormalAngle);
			Sum += ProjectedLength * (Arcs.x + Arcs.y) * 0.25;
#endif
		}
		Visibility = pow(saturate(Sum / SampleParams.x), SampleParams.z);
		Visibility = lerp(1.0, Visibility, saturate((RadiusPixels - SMALLEST_RADIUS) / 6.0));
	}
	return float4(Visibility, PackEdges(Edges), 0.0, 0.0);
}

// Normals face the camera, so a half sphere of 64x64 directions fits the integers that a 16-bit
// float holds exactly.
float PackNormal(float3 Normal)
{
	float2 Flat = Normal.xy / (abs(Normal.x) + abs(Normal.y) + max(-Normal.z, 0.0001));
	float2 Coded = round((float2(Flat.x + Flat.y, Flat.x - Flat.y) * 0.5 + 0.5) * 63.0);
	return Coded.x * 64.0 + Coded.y - 2048.0;
}

float3 UnpackNormal(float Packed)
{
	Packed += 2048.5;
	float High = floor(Packed / 64.0);
	float2 Coded = float2(High, floor(Packed - High * 64.0)) / 63.0 * 2.0 - 1.0;
	float2 Flat = float2(Coded.x + Coded.y, Coded.x - Coded.y) * 0.5;
	return normalize(float3(Flat, abs(Flat.x) + abs(Flat.y) - 1.0));
}

float4 RadiancePixel(float2 Pixel : VPOS) : COLOR0
{
	float2 UV = PixelToUV(Pixel);
	float Depth = SampleDepth(UV, 1.0);
	float4 Radiance = 0.0;
	[branch] if (Depth < SKY_DEPTH * 0.5)
	{
		float2 First = (Pixel * 2.0 + 0.5) * SourceSize.xy;
		float3 Color = tex2Dlod(SourceTexture, float4(First, 0.0, 0.0)).rgb + tex2Dlod(SourceTexture, float4(First + float2(SourceSize.x, 0.0), 0.0, 0.0)).rgb
			+ tex2Dlod(SourceTexture, float4(First + float2(0.0, SourceSize.y), 0.0, 0.0)).rgb + tex2Dlod(SourceTexture, float4(First + SourceSize.xy, 0.0, 0.0)).rgb;
		float2 StepX = float2(BufferSize.z, 0.0);
		float2 StepY = float2(0.0, BufferSize.w);
		float4 Neighbors = float4(SampleDepth(UV - StepX, 1.0), SampleDepth(UV + StepX, 1.0), SampleDepth(UV - StepY, 1.0), SampleDepth(UV + StepY, 1.0));
		float3 Normal = CalculateNormal(CalculateEdges(Depth, Neighbors), ViewPosition(UV, Depth), ViewPosition(UV - StepX, Neighbors.x),
			ViewPosition(UV + StepX, Neighbors.y), ViewPosition(UV - StepY, Neighbors.z), ViewPosition(UV + StepY, Neighbors.w));
		Radiance = float4(clamp(Color * 0.25, 0.0, BRIGHTEST_RADIANCE), PackNormal(Normal));
	}
	return Radiance;
}

float4 BouncePixel(float2 Pixel : VPOS) : COLOR0
{
	float2 UV = PixelToUV(Pixel);
	float Depth = SampleDepth(UV, 1.0);
	float3 Light = 0.0;
	float RadiusPixels = min(RadiusParams.x / (Depth * RadiusParams.w), BounceParams.w);
	[branch] if (Depth < SKY_DEPTH * 0.5 && RadiusPixels > SMALLEST_RADIUS)
	{
		float3 Normal = UnpackNormal(tex2Dlod(RadianceTexture, float4(UV, 0.0, 0.0)).a);
		float3 Center = ViewPosition(UV, Depth * 0.999);
		float3 ToEye = normalize(-Center);
		float2 Cell = fmod(Pixel, 4.0);
		float CellIndex = fmod(Cell.x + Cell.y, 4.0) * 4.0 + Cell.x;
		float DirectionNoise = (CellIndex + 0.5) / 16.0;
		float StepNoise = frac(CellIndex * 0.6180339887);
		float NearestStep = 1.3 / RadiusPixels;
		[loop] for (int Direction = 0; Direction < MAX_DIRECTIONS; ++Direction)
		{
			if (Direction >= SampleParams.x)
			{
				break;
			}
			float SinPhi;
			float CosPhi;
			sincos((Direction + DirectionNoise) / SampleParams.x * PI, SinPhi, CosPhi);
			float2 Omega = float2(CosPhi, -SinPhi) * RadiusPixels;
			float3 DirectionVector = float3(CosPhi, SinPhi, 0.0);
			float3 OrthoDirection = DirectionVector - dot(DirectionVector, ToEye) * ToEye;
			float3 Axis = normalize(cross(OrthoDirection, ToEye));
			float3 ProjectedNormal = Normal - Axis * dot(Normal, Axis);
			float ProjectedLength = max(length(ProjectedNormal), 0.0001);
			float CosNormal = saturate(dot(ProjectedNormal, ToEye) / ProjectedLength);
			float NormalAngle = sign(dot(OrthoDirection, ProjectedNormal)) * FastACos(CosNormal);
			float SinNormal = sin(NormalAngle);

			// The same four sectors as in OcclusionPixel, here with the share of all light each holds.
			float FirstPlace = SinNormal - 1.0;
			float4 Middle = FirstPlace + float4(0.25, 0.75, 1.25, 1.75);
			float4 Cosine = 1.0 - abs(Middle);
			float4 Sine = sign(Middle) * sqrt(saturate(1.0 - Cosine * Cosine));
			float4 Received = saturate(Cosine * CosNormal + Sine * SinNormal);
			Received *= ProjectedLength * (CosNormal + NormalAngle * SinNormal) / dot(Received, 1.0);
			float4 Open = 1.0;
			[loop] for (int Step = 0; Step < MAX_STEPS; ++Step)
			{
				if (Step >= SampleParams.y)
				{
					break;
				}
				float Noise = frac(StepNoise + (Direction + Step * SampleParams.y) * 0.6180339887);
				float Along = pow((Step + Noise) / SampleParams.y, BOUNCE_DISTRIBUTION) + NearestStep;
				float2 Offset = Along * Omega;
				float Level = clamp(log2(length(Offset)) + 1.0 - DEPTH_LEVEL_OFFSET, 1.0, DEPTH_LEVELS - 1.0);
				Offset = round(Offset) * BufferSize.zw;
				[unroll] for (int Side = 0; Side < 2; ++Side)
				{
					float Sign = Side == 0 ? 1.0 : -1.0;
					float2 SampleUV = clamp(UV + Offset * Sign, ViewBounds.xy, ViewBounds.zw);
					float3 Front = ViewPosition(SampleUV, SampleDepth(SampleUV, Level)) - Center;
					float Toward = dot(Front, ToEye);
					float Square = dot(Front, Front);
					float2 Lengths = sqrt(max(float2(Square, Square + (SampleParams.w - 2.0 * Toward) * SampleParams.w), 0.0001));
					float Weight = saturate(Lengths.x * RadiusParams.y + RadiusParams.z);
					float2 Cosines = float2(Toward, Toward - SampleParams.w) / Lengths;
					float2 Places = saturate((Sign * (1.0 - Cosines) - FirstPlace) * 0.5) * 4.0;
					float Low = min(Places.x, Places.y);
					float High = max(Places.x, Places.y);
					float4 Covered = Open * (saturate(High - float4(0.0, 1.0, 2.0, 3.0)) - saturate(Low - float4(0.0, 1.0, 2.0, 3.0))) * Weight;
					Open -= Covered;
					float4 Radiance = tex2Dlod(RadianceTexture, float4(SampleUV, 0.0, 0.0));
					// Surfaces that face away send no light here.
					float Facing = saturate(dot(UnpackNormal(Radiance.a), Front) / Lengths.x * -4.0);
					Light += Radiance.rgb * (dot(Covered, Received) * Facing);
				}
			}
		}
		Light /= SampleParams.x;
	}
	return float4(Light, min(Depth, 60000.0));
}

// Along SourceSize.zw. Taps count as far as they lie in the plane of the pixel's surface.
float4 BounceBlurPixel(float2 Pixel : VPOS) : COLOR0
{
	float2 UV = PixelToUV(Pixel);
	float4 Center = tex2Dlod(BounceTexture, float4(UV, 0.0, 0.0));
	float3 Normal = UnpackNormal(tex2Dlod(RadianceTexture, float4(UV, 0.0, 0.0)).a);
	float3 Position = ViewPosition(UV, Center.a);
	float4 Sum = float4(Center.rgb, 1.0);
	[unroll] for (int Tap = -2; Tap <= 2; ++Tap)
	{
		if (Tap != 0)
		{
			float2 TapUV = clamp(UV + SourceSize.zw * Tap, ViewBounds.xy, ViewBounds.zw);
			float4 Sample = tex2Dlod(BounceTexture, float4(TapUV, 0.0, 0.0));
			float Away = abs(dot(ViewPosition(TapUV, Sample.a) - Position, Normal));
			float Weight = saturate(1.5 - Away / (Center.a * 0.01)) * (abs(Tap) == 2 ? 0.5 : 1.0);
			Sum += float4(Sample.rgb, 1.0) * Weight;
		}
	}
	return float4(Sum.rgb / Sum.a, Center.a);
}

// The light at full size, from the nearest four pixels of half size that share the depth.
float3 SampleBounce(float2 UV)
{
	float Depth = min(SampleDepth(UV, 0.0), 60000.0);
	float2 Place = UV / BounceParams.xy - 0.5;
	float2 Part = frac(Place);
	float2 First = (floor(Place) + 0.5) * BounceParams.xy;
	float4 Sum = 0.0;
	[unroll] for (int Tap = 0; Tap < 4; ++Tap)
	{
		float2 Corner = float2(Tap % 2, Tap / 2);
		float4 Sample = tex2Dlod(BounceTexture, float4(clamp(First + Corner * BounceParams.xy, ViewBounds.xy, ViewBounds.zw), 0.0, 0.0));
		float2 Share = abs(1.0 - Corner - Part) + 0.01;
		Sum += float4(Sample.rgb, 1.0) * (Share.x * Share.y / (0.002 + abs(Sample.a - Depth) / Depth));
	}
	return Sum.rgb / Sum.a;
}

// Five taps with half weight at the ends cover the period of the 4x4 pattern exactly. A tap
// counts as far as the surface reaches it unbroken.
float BlurOcclusion(float2 UV, float2 Step, float2 Center, bool Vertical)
{
	float2 Before1 = tex2Dlod(OcclusionTexture, float4(clamp(UV - Step, ViewBounds.xy, ViewBounds.zw), 0.0, 0.0)).rg;
	float2 Before2 = tex2Dlod(OcclusionTexture, float4(clamp(UV - Step * 2.0, ViewBounds.xy, ViewBounds.zw), 0.0, 0.0)).rg;
	float2 After1 = tex2Dlod(OcclusionTexture, float4(clamp(UV + Step, ViewBounds.xy, ViewBounds.zw), 0.0, 0.0)).rg;
	float2 After2 = tex2Dlod(OcclusionTexture, float4(clamp(UV + Step * 2.0, ViewBounds.xy, ViewBounds.zw), 0.0, 0.0)).rg;
	float4 Edges = UnpackEdges(Center.y);
	float4 EdgesB1 = UnpackEdges(Before1.y);
	float4 EdgesB2 = UnpackEdges(Before2.y);
	float4 EdgesA1 = UnpackEdges(After1.y);
	float4 EdgesA2 = UnpackEdges(After2.y);
	float2 Own = Vertical ? Edges.zw : Edges.xy;
	float2 B1 = Vertical ? EdgesB1.zw : EdgesB1.xy;
	float2 B2 = Vertical ? EdgesB2.zw : EdgesB2.xy;
	float2 A1 = Vertical ? EdgesA1.zw : EdgesA1.xy;
	float2 A2 = Vertical ? EdgesA2.zw : EdgesA2.xy;
	float4 Weights;
	Weights.x = Own.x * B1.y;
	Weights.y = Weights.x * B1.x * B2.y * 0.5;
	Weights.z = Own.y * A1.x;
	Weights.w = Weights.z * A1.y * A2.x * 0.5;
	return (Center.x + dot(Weights, float4(Before1.x, Before2.x, After1.x, After2.x))) / (1.0 + dot(Weights, 1.0));
}

float4 BlurPixel(float2 Pixel : VPOS) : COLOR0
{
	float2 UV = PixelToUV(Pixel);
	float2 Center = tex2Dlod(OcclusionTexture, float4(UV, 0.0, 0.0)).rg;
	return float4(BlurOcclusion(UV, float2(BufferSize.z, 0.0), Center, false), Center.y, 0.0, 0.0);
}

// The second half of the blur. The scene is multiplied by it.
float4 ApplyPixel(float2 Pixel : VPOS) : COLOR0
{
	float2 UV = PixelToUV(Pixel);
	float2 Center = tex2Dlod(OcclusionTexture, float4(UV, 0.0, 0.0)).rg;
	float Visibility = max(BlurOcclusion(UV, float2(0.0, BufferSize.w), Center, true), ApplyParams.w);
	float3 Factor = lerp(ApplyParams.rgb, 1.0, Visibility);
#if BOUNCE_LIGHT
	// The scene's color stands in for the surface's own, evened out by its brightness.
	float3 Scene = max(tex2Dlod(SourceTexture, float4(UV, 0.0, 0.0)).rgb, 0.0);
	Factor += SampleBounce(UV) * (BounceParams.z / (max(max(Scene.r, Scene.g), Scene.b) + REFLECTANCE_MIDPOINT));
#endif
	return float4(Factor, Visibility);
}

float4 BounceDebugPixel(float2 Pixel : VPOS) : COLOR0
{
	return float4(SampleBounce(PixelToUV(Pixel)) * BounceParams.z, 1.0);
}
)hlsl";
}
