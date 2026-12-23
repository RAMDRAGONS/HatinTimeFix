#pragma once

// The ray march and blur of the game's own screen-space reflections, from
// ScreenSpaceReflectionPixelShader.usf of the experimental branch (Gears for Breakfast).
// SSR_QUALITY: 1 Low, 2 High, 3 Very High.
namespace reflectionshaders
{
	inline constexpr char source[] = R"hlsl(
float4 BufferSize : register(c0);              // size, 1 / size
float4 ScreenPositionScaleBias : register(c1);
float4 MinZ_MaxZRatio : register(c2);
float4 InvProjectionScale : register(c3);
float4 HeightParams : register(c4);            // world up in view space, highest climb of a ray
float4 ViewBounds : register(c5);              // texture coordinates of this view: min, max
float4 WorldToViewX : register(c6);
float4 WorldToViewY : register(c7);
float4 WorldToViewZ : register(c8);
float4 TraceSettings : register(c9);           // debug view, this ray, steps per ray, 1 / rays
float4 RangeSettings : register(c10);          // RangePixel: 1 / source size, 1 for the scene itself
                                               // TracePixel: texture coordinates to those of the tiles

sampler2D SceneColorTexture : register(s0);    // a: encoded depth
sampler2D SurfaceTexture : register(s1);       // world reflection vector * (1 + mip level), depth
sampler2D BlueNoiseTexture : register(s2);
sampler2D TracedTexture : register(s3);        // also the source of RangePixel
sampler2D DepthRangeTexture : register(s4);    // least and greatest encoded depth of each tile

#define ROUGHNESS_LIMIT 0.45
#define InvDepthScale (-1.0 / MinZ_MaxZRatio.x)

// Steps that are tested at once against the tiles: the small block is for long strides, which
// outgrow the tiles. The limit is on what the compiler gets through in a second or two.
#define BLOCK_STEPS 16.0
#define SMALL_BLOCK_STEPS 4.0
#define MAX_BLOCKS 32
#define SMALLEST_TILE_LEVEL 3.0 // 8 pixels
#define LARGEST_TILE_LEVEL 9.0

// How much of the roughness scatters the rays. At Very High the blur covers the rest.
#if SSR_QUALITY == 3
#define JITTER 0.5
#define OPACITY_BOOST 3.0
#else
#define JITTER 1.0
#define OPACITY_BOOST 1.0
#endif

float2 PixelToUV(float2 Pixel)
{
	return (Pixel + 0.5) * BufferSize.zw;
}

float CalcSceneDepth(float2 UV)
{
	float Encoded = tex2Dlod(SceneColorTexture, float4(UV, 0.0, 0.0)).a - (1.0 - MinZ_MaxZRatio.y);
	// Sky never wrote a depth.
	return abs(Encoded) > 1e-7 ? -MinZ_MaxZRatio.x / Encoded : 0.0;
}

// 1 / depth, which unlike the depth itself changes evenly along a line on the screen. Sky is 0.
float CalcInvDepth(float2 UV)
{
	return (tex2Dlod(SceneColorTexture, float4(UV, 0.0, 0.0)).a - (1.0 - MinZ_MaxZRatio.y)) * InvDepthScale;
}

// Least and greatest 1 / depth around a stretch of a ray no longer than a tile of that level.
float2 CalcInvDepthRange(float2 From, float2 To, float Level)
{
	From *= RangeSettings.xy;
	To *= RangeSettings.xy;
	Level -= SMALLEST_TILE_LEVEL;
	float2 A = tex2Dlod(DepthRangeTexture, float4(From, 0.0, Level)).rg;
	float2 B = tex2Dlod(DepthRangeTexture, float4(To, 0.0, Level)).rg;
	float2 C = tex2Dlod(DepthRangeTexture, float4(From.x, To.y, 0.0, Level)).rg;
	float2 D = tex2Dlod(DepthRangeTexture, float4(To.x, From.y, 0.0, Level)).rg;
	float2 Range = float2(min(min(A.x, B.x), min(C.x, D.x)), max(max(A.y, B.y), max(C.y, D.y)));
	return (Range - (1.0 - MinZ_MaxZRatio.y)) * InvDepthScale;
}

// Halves the resolution, keeping the least and greatest of every four depths.
float4 RangePixel(float2 Pixel : VPOS) : COLOR0
{
	float2 UV = (Pixel * 2.0 + 0.5) * RangeSettings.xy;
	float4 A = tex2Dlod(TracedTexture, float4(UV, 0.0, 0.0));
	float4 B = tex2Dlod(TracedTexture, float4(UV + float2(RangeSettings.x, 0.0), 0.0, 0.0));
	float4 C = tex2Dlod(TracedTexture, float4(UV + float2(0.0, RangeSettings.y), 0.0, 0.0));
	float4 D = tex2Dlod(TracedTexture, float4(UV + RangeSettings.xy, 0.0, 0.0));
	bool FromScene = RangeSettings.z > 0.5;
	float4 Least = FromScene ? float4(A.a, B.a, C.a, D.a) : float4(A.r, B.r, C.r, D.r);
	float4 Greatest = FromScene ? Least : float4(A.g, B.g, C.g, D.g);
	Least.xy = min(Least.xy, Least.zw);
	Greatest.xy = max(Greatest.xy, Greatest.zw);
	return float4(min(Least.x, Least.y), max(Greatest.x, Greatest.y), 0.0, 0.0);
}

float3 SampleSceneColor(float2 UV)
{
	// Scene color is unclamped HDR and would overflow the 16-bit targets.
	return clamp(tex2Dlod(SceneColorTexture, float4(clamp(UV, ViewBounds.xy, ViewBounds.zw), 0.0, 0.0)).rgb, 0.0, 64.0);
}

float3 ReconstructViewPosition(float2 UV, float SceneDepth)
{
	float2 ClipXY = (UV - ScreenPositionScaleBias.wz) / ScreenPositionScaleBias.xy;
	return float3(ClipXY * SceneDepth * InvProjectionScale.xy, SceneDepth);
}

// False where nothing reflective is visible: other surfaces leave what was behind them.
bool ReadSurface(float2 UV, float SceneDepth, out float3 Reflection, out float Roughness)
{
	float4 Surface = tex2Dlod(SurfaceTexture, float4(UV, 0.0, 0.0));
	float Length = length(Surface.xyz);
	Reflection = Surface.xyz / max(Length, 0.0001);
	Roughness = pow(max(Length - 1.0, 0.0) * 0.1, 0.8);
	return Length > 0.5 && abs(Surface.w - SceneDepth) < max(SceneDepth * 0.01, 1.0);
}

float3 JitterReflection(float3 Incident, float3 N, float Roughness, float2 Xi)
{
	float Alpha = Roughness * Roughness;
	float Phi = Xi.x * 6.2831853;
	float CosTheta = sqrt((1.0 - Xi.y) / max(1.0 + (Alpha * Alpha - 1.0) * Xi.y, 0.0001));
	float SinTheta = sqrt(max(1.0 - CosTheta * CosTheta, 0.0));
	float3 Up = abs(N.z) < 0.999 ? float3(0.0, 0.0, 1.0) : float3(1.0, 0.0, 0.0);
	float3 Tangent = normalize(cross(Up, N));
	float3 Bitangent = cross(N, Tangent);
	float3 H = Tangent * (SinTheta * cos(Phi)) + Bitangent * (SinTheta * sin(Phi)) + N * CosTheta;
	return reflect(Incident, H);
}

// Three rings around the center. Weights fall off with distance.
#define KERNEL_SIZE 24
static const float3 Kernel[KERNEL_SIZE] =
{
	float3(-1, -1, 1), float3(0, -1, 2), float3(1, -1, 1), float3(-1, 0, 2),
	float3(1, 0, 2), float3(-1, 1, 1), float3(0, 1, 2), float3(1, 1, 1),
	float3(-2, -2, 0.5), float3(0, -2, 1), float3(2, -2, 0.5), float3(-2, 0, 1),
	float3(2, 0, 1), float3(-2, 2, 0.5), float3(0, 2, 1), float3(2, 2, 0.5),
	float3(-2, -1, 0.5), float3(-1, -2, 0.5), float3(1, -2, 0.5), float3(2, -1, 0.5),
	float3(-2, 1, 0.5), float3(-1, 2, 0.5), float3(1, 2, 0.5), float3(2, 1, 0.5)
};
#define KERNEL_CENTER 4.0
#define KERNEL_WEIGHT 26.0

// Pixels a surface of this roughness spreads its reflection over, out of Widest.
float BlurRadius(float Roughness, float Widest)
{
	float Radius = saturate(Roughness / ROUGHNESS_LIMIT);
	return Radius * Radius * Widest;
}

float3 SampleHitColor(float2 HitUV, float Roughness)
{
#if SSR_QUALITY == 3
	float Radius = BlurRadius(Roughness, 64.0);
	if (Radius >= 0.5)
	{
		float3 Color = SampleSceneColor(HitUV) * KERNEL_CENTER;
		[unroll] for (int Tap = 0; Tap < KERNEL_SIZE; ++Tap)
		{
			Color += SampleSceneColor(HitUV + Radius * BufferSize.zw * Kernel[Tap].xy) * Kernel[Tap].z;
		}
		return Color / KERNEL_WEIGHT;
	}
#endif
	return SampleSceneColor(HitUV);
}

// Offset moves the steps by up to one, so thin objects between them turn into grain, not slices.
float4 MarchReflection(float3 R, float3 P, float2 UV, float Roughness, float Offset)
{
	float4 Hit = 0;
	// Reflections heading back toward the camera cannot hit scene geometry.
	if (R.z > 0.01)
	{
		float3 ViewUp = HeightParams.xyz;
		float Height = max(HeightParams.w, 1.0);
		float Up = dot(R, ViewUp);
		// Reach stays based on 16 steps. Extra steps only fill the gaps.
		float BaseMaxDist = max(P.z * 0.025, 6.0) * 16.0;
		// Climb only as far as the height allows.
		float MaxDist = BaseMaxDist;
		if (Up > 0.02)
		{
			MaxDist = min(Height / Up, max(BaseMaxDist, Height * 8.0));
		}
		float3 RayEnd = P + R * MaxDist;

		// Equal view-space steps project to uneven screen gaps, which show up as stacked slices.
		// March evenly in screen space, then search the crossing so neighboring pixels meet.
		float2 EndClip = RayEnd.xy / (RayEnd.z * InvProjectionScale.xy);
		float2 RayUV = EndClip * ScreenPositionScaleBias.xy + ScreenPositionScaleBias.wz - UV;

		// Stop at the edge of the view so every step lands on a pixel that can actually hit.
		float2 EdgeUV = RayUV > 0.0 ? ViewBounds.zw : ViewBounds.xy;
		float2 EdgeT = abs(RayUV) > 1e-6 ? (EdgeUV - UV) / RayUV : 1.0;
		float TEdge = saturate(min(EdgeT.x, EdgeT.y));
		float2 ClippedRay = RayUV * TEdge;
		float RayPixels = length(ClippedRay * BufferSize.xy);
		// 1/z is linear in screen t, so an even screen step still lies on the reflection ray.
		float InvZ0 = 1.0 / max(P.z, 0.001);
		float InvZEdge = lerp(InvZ0, 1.0 / RayEnd.z, TEdge);
		float MarchSteps = clamp(ceil(RayPixels), 1.0, TraceSettings.z);

		// A ray that travels away from the camera cannot hit a surface closer than its origin. That
		// one is an object in front, which would be painted onto the floor behind it.
		bool Away = InvZEdge <= InvZ0;
		float NearestInvZ = Away && P.z > 2.001 ? 1.0 / (P.z - 2.0) : 1000.0;

		bool Found = false;
		float Lo = 0.0;
		float Hi = 0.0;
		float PrevT = 0.0;
		float PrevBehind = 0.0; // the ray starts on a visible surface
		// The first pixel and a half are the surface itself.
		float2 RaySize = abs(ClippedRay) * BufferSize.xy;
		float StepIndex = floor(1.5 / max(max(RaySize.x, RaySize.y), 0.001) * MarchSteps + Offset);
		float Stride = max(RaySize.x, RaySize.y) / MarchSteps;
		bool Outgrown = Stride * (BLOCK_STEPS - 1.0) > exp2(LARGEST_TILE_LEVEL);
		float BlockSteps = Outgrown && MarchSteps <= MAX_BLOCKS * SMALL_BLOCK_STEPS ? SMALL_BLOCK_STEPS : BLOCK_STEPS;
		float TileLevel = max(ceil(log2(max(Stride * (BlockSteps - 1.0), 1.0))), SMALLEST_TILE_LEVEL);
		[loop] for (int Block = 0; Block < MAX_BLOCKS; ++Block)
		{
			if (Found || StepIndex >= MarchSteps)
			{
				break;
			}
			float2 Ends = float2(StepIndex + 1.0, min(StepIndex + BlockSteps, MarchSteps));
			Ends = (Ends - Offset) / MarchSteps;
			float2 TileInvZ = CalcInvDepthRange(UV + ClippedRay * Ends.x, UV + ClippedRay * Ends.y, TileLevel);
			float2 EndInvZ = max(lerp(InvZ0, InvZEdge, Ends), 0.0001);
			bool AllFront = TileInvZ.y <= min(EndInvZ.x, EndInvZ.y) || TileInvZ.x > NearestInvZ;
			bool AllBehind = TileInvZ.x > max(EndInvZ.x, EndInvZ.y) && TileInvZ.y <= NearestInvZ;
			if (TileLevel <= LARGEST_TILE_LEVEL && (PrevBehind > 0.5 ? AllBehind : AllFront))
			{
				PrevT = Ends.y;
				StepIndex += BlockSteps;
				continue;
			}
			[loop] for (int Step = 0; Step < BLOCK_STEPS / 4.0; ++Step)
			{
				if (Found || StepIndex >= MarchSteps || Step * 4.0 >= BlockSteps)
				{
					break;
				}
				// Four at once, so that their depths do not wait for each other.
				float4 Index = StepIndex + float4(1.0, 2.0, 3.0, 4.0);
				float4 T = (Index - Offset) / MarchSteps;
				float4 SceneInvZ = float4(CalcInvDepth(UV + ClippedRay * T.x), CalcInvDepth(UV + ClippedRay * T.y),
					CalcInvDepth(UV + ClippedRay * T.z), CalcInvDepth(UV + ClippedRay * T.w));
				float4 RayInvZ = max(lerp(InvZ0, InvZEdge, T), 0.0001);
				float4 Behind = (SceneInvZ > RayInvZ ? 1.0 : 0.0) * (SceneInvZ <= NearestInvZ ? 1.0 : 0.0) * (Index <= MarchSteps ? 1.0 : 0.0);
				float4 Crossing = Behind * (1.0 - float4(PrevBehind, Behind.xyz));
				if (dot(Crossing, 1.0) > 0.0)
				{
					// The search below narrows the step down, so a gap that is left after it is the
					// edge of an object the ray passes behind.
					Lo = Crossing.x > 0.0 ? PrevT : (Crossing.y > 0.0 ? T.x : (Crossing.z > 0.0 ? T.y : T.z));
					Hi = Crossing.x > 0.0 ? T.x : (Crossing.y > 0.0 ? T.y : (Crossing.z > 0.0 ? T.z : T.w));
					Found = true;
				}
				PrevT = T.w;
				PrevBehind = Behind.w;
				StepIndex += 4.0;
			}
		}

		if (Found)
		{
			float ViewZ = 1.0 / max(lerp(InvZ0, InvZEdge, Hi), 0.0001);
			float PrevViewZ = 1.0 / max(lerp(InvZ0, InvZEdge, Lo), 0.0001);
			float Thickness = max(abs(ViewZ - PrevViewZ) * 0.04, max(ViewZ * 0.005, 4.0));
			// Eight halvings bring a stride of many pixels inside one pixel.
			[loop] for (int Refine = 0; Refine < 8; ++Refine)
			{
				float Mid = (Lo + Hi) * 0.5;
				float SceneInvZ = CalcInvDepth(UV + ClippedRay * Mid);
				if (SceneInvZ > max(lerp(InvZ0, InvZEdge, Mid), 0.0001) && SceneInvZ <= NearestInvZ)
				{
					Hi = Mid;
				}
				else
				{
					Lo = Mid;
				}
			}

			float2 HitUV = UV + ClippedRay * Hi;
			ViewZ = 1.0 / max(lerp(InvZ0, InvZEdge, Hi), 0.0001);
			float Rise = dot(ReconstructViewPosition(HitUV, ViewZ) - P, ViewUp);
			float HitDepth = CalcSceneDepth(HitUV);
			float Delta = ViewZ - HitDepth;
			float2 PixelDelta = abs(HitUV - UV) * BufferSize.xy;
			bool OffRay = Away && HitDepth + 2.0 < P.z;
			if (max(PixelDelta.x, PixelDelta.y) > 1.5 && Rise <= Height && HitDepth > 0.001 && !OffRay
				&& Delta > 0.0 && Delta < Thickness)
			{
				float2 Edge = saturate(min(HitUV - ViewBounds.xy, ViewBounds.zw - HitUV) / (ViewBounds.zw - ViewBounds.xy) * 8.0);
				// Fade the top of the allowed height back to the cube map instead of slicing it.
				float HeightFade = saturate((Height - Rise) / max(min(Height * 0.15, 64.0), 1.0));
				// A real crossing sits on the surface. A leftover gap is a false slice.
				float Fit = saturate(1.0 - Delta / Thickness);
				float Confidence = Edge.x * Edge.y * HeightFade * max(Fit, 0.5);
				Hit = float4(SampleHitColor(HitUV, Roughness), saturate(Confidence * OPACITY_BOOST));
			}
		}
	}
	return Hit;
}

// Traces one ray per pixel; the passes of all rays are added up. Colors are stored multiplied by
// their confidence, so filtering does not darken the edges.
float4 TracePixel(float2 Pixel : VPOS) : COLOR0
{
	float2 UV = PixelToUV(Pixel);
	float SceneDepth = CalcSceneDepth(UV);
	float3 Reflection;
	float Roughness;
	bool Reflective = ReadSurface(UV, SceneDepth, Reflection, Roughness);
	float4 Color = 0;
	[branch] if (Reflective && Roughness < ROUGHNESS_LIMIT && SceneDepth > 0.001)
	{
		float3 P = ReconstructViewPosition(UV, SceneDepth);
		float3 Incident = normalize(P);
		float3 R = float3(dot(Reflection, WorldToViewX.xyz), dot(Reflection, WorldToViewY.xyz), dot(Reflection, WorldToViewZ.xyz));
		float2 NoiseUV = (Pixel + 0.5) / 64.0;
		float2 Xi = tex2Dlod(BlueNoiseTexture, float4(NoiseUV, 0.0, 0.0)).rg;
		float Offset = tex2Dlod(BlueNoiseTexture, float4(NoiseUV + float2(0.5, 0.0), 0.0, 0.0)).r;
		float3 N = normalize(R - Incident + float3(0.0, 0.0, -1e-5));
		// Irrational steps spread any number of rays evenly.
		Xi = frac(Xi + TraceSettings.y * float2(0.7548777, 0.5698403));
		Offset = frac(Offset + TraceSettings.y * 0.6180340);
#if SSR_QUALITY >= 2
		R = JitterReflection(Incident, N, Roughness * JITTER, Xi);
#endif
		Color = MarchReflection(R, P, UV, Roughness, Offset);
		Color.rgb *= Color.a;
		Color *= TraceSettings.w;
	}
	return Color;
}

// The march writes a single confidence that cuts off in one pixel. Feather it over the
// roughness radius; the color inside stays as the march wrote it.
float4 BlurPixel(float2 Pixel : VPOS) : COLOR0
{
	float2 UV = PixelToUV(Pixel);
	float4 Center = tex2Dlod(TracedTexture, float4(UV, 0.0, 0.0));
	float3 Reflection;
	float Roughness;
	bool Reflective = ReadSurface(UV, CalcSceneDepth(UV), Reflection, Roughness);
	float Radius = BlurRadius(Roughness, 128.0);
	float4 Color = Center;
	[branch] if (Reflective && Roughness < ROUGHNESS_LIMIT && Radius >= 0.5)
	{
		float3 Sum = Center.rgb * KERNEL_CENTER;
		float Alpha = Center.a * KERNEL_CENTER;
		[unroll] for (int Tap = 0; Tap < KERNEL_SIZE; ++Tap)
		{
			float2 TapUV = clamp(UV + Radius * BufferSize.zw * Kernel[Tap].xy, ViewBounds.xy, ViewBounds.zw);
			float4 Sample = tex2Dlod(TracedTexture, float4(TapUV, 0.0, 0.0));
			Sum += Sample.rgb * Kernel[Tap].z;
			Alpha += Sample.a * Kernel[Tap].z;
		}
		// A miss next to the cutoff has no color of its own and would fade to black.
		Color.rgb = Center.a > 0.001 ? Center.rgb / Center.a : Sum / max(Alpha, 0.001);
		Color.a = saturate(Alpha / KERNEL_WEIGHT);
		Color.rgb *= Color.a;
	}
	return Color;
}

float4 DebugPixel(float2 Pixel : VPOS) : COLOR0
{
	float2 UV = PixelToUV(Pixel);
	float4 Traced = tex2Dlod(TracedTexture, float4(UV, 0.0, 0.0));
	float3 Reflection;
	float Roughness;
	bool Reflective = ReadSurface(UV, CalcSceneDepth(UV), Reflection, Roughness);
	float3 Surface = Reflective ? (Roughness < ROUGHNESS_LIMIT ? Reflection * 0.5 + 0.5 : float3(0.2, 0.0, 0.0)) : 0.0;
	float3 Color = TraceSettings.x > 2.5 ? Surface : (TraceSettings.x > 1.5 ? Traced.aaa : Traced.rgb);
	return float4(Color, 1.0);
}
)hlsl";
}
