#include "engine/compositor.h"

#include <d3dcompiler.h>

#include <QColor>
#include <QFont>
#include <QImage>
#include <QFontMetrics>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QRegularExpression>
#include <QStringList>
#include <QString>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <stdexcept>

#include "engine/gpu_device.h"
#include "media_probe.h"

using Microsoft::WRL::ComPtr;

namespace {

constexpr size_t kMaxPlaneViews = 512;
// Captions that highlight each word need one picture per word, so a line of seven takes eight.
constexpr size_t kMaxTextTextures = 64;
constexpr size_t kMaxImages = 32;
constexpr double kPi = 3.14159265358979323846;

const char kLayerShader[] = R"(
Texture2D<float> LumaPlane : register(t0);
Texture2D<float2> ChromaPlane : register(t1);
Texture2D<float4> TextPicture : register(t0);
Texture2D<float> MaskPlane : register(t2);
SamplerState LinearSampler : register(s0);

cbuffer Constants : register(b0) {
  float4 position_x;    // Where each corner goes: x = dot(xyz, (u, v, 1)).
  float4 position_y;
  float2 uv_scale;      // Decoder surfaces are padded, so this crops the padding.
  float2 footprint;     // One output pixel, measured in source UV.
  float y_offset;
  float y_scale;
  float c_offset;
  float c_scale;
  float r_from_v;
  float g_from_u;
  float g_from_v;
  float b_from_u;
  float opacity;
  float brightness;
  float contrast;
  float saturation;
  float temperature;
  int taps;
  int use_mask;
  float mask_low;
  float2 mask_uv_scale;
  float mask_high;
  float padding;
  float4 fill;          // Premultiplied colour behind the subject.
};

struct VsOut { float4 position : SV_Position; float2 uv : TEXCOORD0; };

VsOut VsMain(uint id : SV_VertexID) {
  VsOut output;
  float2 corner = float2(id & 1, id >> 1);
  float2 unit = corner * 2 - 1;
  output.position = float4(dot(position_x.xyz, float3(unit, 1)), dot(position_y.xyz, float3(unit, 1)), 0, 1);
  output.uv = corner;
  return output;
}

// Averages a grid of samples across each output pixel. A single bilinear sample
// would skip source pixels when shrinking 2.7K or 4K, which makes detail shimmer.
float4 VideoMain(VsOut input) : SV_Target {
  float2 centre = input.uv * uv_scale;
  float luma = 0;
  float2 chroma = 0;
  for (int row = 0; row < taps; ++row) {
    for (int column = 0; column < taps; ++column) {
      float2 uv = centre + ((float2(column, row) + 0.5) / taps - 0.5) * footprint;
      luma += LumaPlane.SampleLevel(LinearSampler, uv, 0);
      chroma += ChromaPlane.SampleLevel(LinearSampler, uv, 0);
    }
  }
  float weight = 1.0 / (taps * taps);
  float y = (luma * weight - y_offset) * y_scale;
  float2 c = (chroma * weight - c_offset) * c_scale;
  float3 rgb = float3(y + r_from_v * c.y, y + g_from_u * c.x + g_from_v * c.y, y + b_from_u * c.x);

  rgb += float3(temperature, 0, -temperature) * 0.15;
  rgb = (rgb - 0.5) * contrast + 0.5 + brightness;
  float grey = dot(rgb, float3(0.2126, 0.7152, 0.0722));
  rgb = lerp(float3(grey, grey, grey), rgb, saturation);
  rgb = saturate(rgb);

  if (use_mask != 0) {
    float solid = MaskPlane.SampleLevel(LinearSampler, input.uv * mask_uv_scale, 0);
    solid = saturate((solid - mask_low) / (mask_high - mask_low));
    float4 subject = float4(rgb * solid, solid);
    return (subject + fill * (1 - solid)) * opacity;
  }
  return float4(rgb * opacity, opacity);
}

// Text and photos are already premultiplied. Photos have smaller copies of themselves
// built in, and this picks the right size, so a huge photo doesn't shimmer when shrunk.
float4 TextMain(VsOut input) : SV_Target {
  return TextPicture.Sample(LinearSampler, input.uv) * opacity;
}

// Transparent video arrives premultiplied. The colour controls need the plain colour, so
// this divides alpha out, applies the same steps as VideoMain, and multiplies it back in.
float4 AlphaVideoMain(VsOut input) : SV_Target {
  float4 picture = TextPicture.Sample(LinearSampler, input.uv);
  float3 rgb = picture.a > 0.0001 ? picture.rgb / picture.a : float3(0, 0, 0);
  rgb += float3(temperature, 0, -temperature) * 0.15;
  rgb = (rgb - 0.5) * contrast + 0.5 + brightness;
  float grey = dot(rgb, float3(0.2126, 0.7152, 0.0722));
  rgb = lerp(float3(grey, grey, grey), rgb, saturation);
  rgb = saturate(rgb);
  return float4(rgb * picture.a, picture.a) * opacity;
}
)";

// Turns finished RGB pictures back into the BT.709 limited-range YUV that encoders take.
const char kConvertShader[] = R"(
Texture2D<float4> Picture : register(t0);
SamplerState LinearSampler : register(s0);

struct VsOut { float4 position : SV_Position; float2 uv : TEXCOORD0; };

VsOut VsMain(uint id : SV_VertexID) {
  VsOut output;
  float2 uv = float2((id << 1) & 2, id & 2);
  output.position = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
  output.uv = uv;
  return output;
}

float LumaMain(VsOut input) : SV_Target {
  float3 rgb = Picture.SampleLevel(LinearSampler, input.uv, 0).rgb;
  return dot(rgb, float3(0.2126, 0.7152, 0.0722)) * (219.0 / 255.0) + 16.0 / 255.0;
}

// The viewport is half size, so bilinear sampling averages each 2x2 block of pixels.
float2 ChromaMain(VsOut input) : SV_Target {
  float3 rgb = Picture.SampleLevel(LinearSampler, input.uv, 0).rgb;
  float u = (rgb.b - dot(rgb, float3(0.2126, 0.7152, 0.0722))) / 1.8556;
  float v = (rgb.r - dot(rgb, float3(0.2126, 0.7152, 0.0722))) / 1.5748;
  return float2(u, v) * (224.0 / 255.0) + 128.0 / 255.0;
}
)";

// The effect passes. Pictures here are premultiplied and canvas-sized. Parameters come
// from the effect catalogue in order: a holds the first four, b the next four.
const char kEffectShader[] = R"(
Texture2D<float4> Source : register(t0);
Texture2D<float4> Original : register(t1);
SamplerState LinearSampler : register(s0);

cbuffer Fx : register(b0) {
  float2 texel;   // One pixel, in UV.
  uint seed;      // The timeline frame, so noise is the same in preview and export.
  float aspect;   // Width over height.
  float4 a;
  float4 b;
};

struct VsOut { float4 position : SV_Position; float2 uv : TEXCOORD0; };

float4 tap(float2 uv) { return Source.SampleLevel(LinearSampler, uv, 0); }

uint hash_u(uint x) {
  x ^= x >> 16; x *= 0x7feb352dU;
  x ^= x >> 15; x *= 0x846ca68bU;
  x ^= x >> 16;
  return x;
}
float rand(uint2 p, uint s) {
  return (hash_u(p.x * 1973u + p.y * 9277u + s * 26699u + 1u) & 0xFFFFFFu) / 16777216.0;
}
float luma_of(float3 rgb) { return dot(rgb, float3(0.2126, 0.7152, 0.0722)); }

// A 25-tap gaussian along one axis. a.x is the radius as a fraction of the height.
float4 blur_along(float2 uv, float2 axis, float radius_px) {
  float4 sum = 0;
  float total = 0;
  float step_px = radius_px / 12.0;
  for (int i = -12; i <= 12; ++i) {
    float w = exp(-0.5 * (i / 12.0 * 2.5) * (i / 12.0 * 2.5));
    sum += tap(uv + axis * (i * step_px)) * w;
    total += w;
  }
  return sum / total;
}

float4 BlurH(VsOut input) : SV_Target {
  float radius_px = a.x / texel.y;
  if (radius_px < 0.5) return tap(input.uv);
  return blur_along(input.uv, float2(texel.x, 0), radius_px);
}
float4 BlurV(VsOut input) : SV_Target {
  float radius_px = a.x / texel.y;
  if (radius_px < 0.5) return tap(input.uv);
  return blur_along(input.uv, float2(0, texel.y), radius_px);
}

// Glow: a = (intensity, radius, threshold). The first pass keeps only the bright parts
// and blurs them across, the second blurs them down and adds them to the original.
float4 GlowH(VsOut input) : SV_Target {
  float radius_px = a.y / texel.y;
  float2 axis = float2(texel.x, 0);
  float4 sum = 0;
  float total = 0;
  float step_px = radius_px / 12.0;
  for (int i = -12; i <= 12; ++i) {
    float4 s = tap(input.uv + axis * (i * step_px));
    float l = luma_of(s.rgb) / max(s.a, 0.001);
    float keep = saturate((l - a.z) / max(1.0 - a.z, 0.001));
    float w = exp(-0.5 * (i / 12.0 * 2.5) * (i / 12.0 * 2.5));
    sum += s * keep * w;
    total += w;
  }
  return sum / total;
}
float4 GlowV(VsOut input) : SV_Target {
  float radius_px = a.y / texel.y;
  float2 axis = float2(0, texel.y);
  float4 sum = 0;
  float total = 0;
  float step_px = radius_px / 12.0;
  for (int i = -12; i <= 12; ++i) {
    float w = exp(-0.5 * (i / 12.0 * 2.5) * (i / 12.0 * 2.5));
    sum += tap(input.uv + axis * (i * step_px)) * w;
    total += w;
  }
  float4 glow = sum / total;
  return saturate(Original.SampleLevel(LinearSampler, input.uv, 0) + glow * a.x);
}

// RGB split: a = (amount, angle in degrees). Red and blue move apart along the angle.
float4 RgbSplit(VsOut input) : SV_Target {
  float angle = radians(a.y);
  float2 offset = float2(cos(angle) / aspect, sin(angle)) * a.x;
  float4 red = tap(input.uv + offset);
  float4 green = tap(input.uv);
  float4 blue = tap(input.uv - offset);
  return float4(red.r, green.g, blue.b, max(red.a, max(green.a, blue.a)));
}

// Glitch: a = (intensity, block height). Bands of the picture slide sideways, with their
// colour channels pulled apart, and the pattern changes every third frame.
float4 Glitch(VsOut input) : SV_Target {
  uint step_index = seed / 3u;
  uint band = (uint)(input.uv.y / max(a.y, 0.005));
  float chance = rand(uint2(band, 3u), step_index);
  if (chance >= a.x * 0.45) return tap(input.uv);
  float shift = (rand(uint2(band, 11u), step_index) - 0.5) * a.x * 0.3;
  float4 red = tap(input.uv + float2(shift * 1.25, 0));
  float4 green = tap(input.uv + float2(shift, 0));
  float4 blue = tap(input.uv + float2(shift * 0.75, 0));
  return float4(red.r, green.g, blue.b, max(red.a, max(green.a, blue.a)));
}

// Vignette: a = (amount, softness). Darkens towards the corners.
float4 Vignette(VsOut input) : SV_Target {
  float4 s = tap(input.uv);
  float2 p = (input.uv - 0.5) * float2(aspect, 1);
  float r = length(p) / length(float2(0.5 * aspect, 0.5));
  float inner = lerp(0.75, 0.1, a.y);
  float shade = 1.0 - a.x * smoothstep(inner, 1.0, r);
  return float4(s.rgb * shade, s.a);
}

// Film grain: a = (amount, grain size in pixels). Strongest in the midtones.
float4 Grain(VsOut input) : SV_Target {
  float4 s = tap(input.uv);
  // The grain is sized for a 1080-high picture and scales with it, so a small preview
  // and a large export show the same pattern.
  float grain_px = max(1.0, a.y / (1080.0 * texel.y));
  uint2 cell = (uint2)(input.uv / texel / grain_px);
  float n = rand(cell, seed) + rand(cell, seed + 7919u) - 1.0;
  float l = luma_of(s.rgb) / max(s.a, 0.001);
  float weight = 1.0 - 0.6 * abs(2.0 * l - 1.0);
  float3 rgb = s.rgb + n * a.x * 0.4 * weight * s.a;
  return float4(clamp(rgb, 0, s.a), s.a);
}
)";

// Mixes the outgoing picture (From) into the incoming one (To). Both are premultiplied and
// canvas-sized. mode matches transition_catalogue(): 1 wipe, 2 slide, 3 zoom, 4 blur, 5 glitch, 6 flash.
const char kTransitionShader[] = R"(
Texture2D<float4> From : register(t0);
Texture2D<float4> To : register(t1);
SamplerState LinearSampler : register(s0);

cbuffer Tx : register(b0) {
  float2 texel;
  uint seed;       // The timeline frame, so glitch bands are the same in preview and export.
  float aspect;
  float progress;
  uint mode;
  float2 padding;
};

struct VsOut { float4 position : SV_Position; float2 uv : TEXCOORD0; };

VsOut VsMain(uint id : SV_VertexID) {
  VsOut output;
  float2 uv = float2((id << 1) & 2, id & 2);
  output.position = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
  output.uv = uv;
  return output;
}

uint hash_u(uint x) {
  x ^= x >> 16; x *= 0x7feb352dU;
  x ^= x >> 15; x *= 0x846ca68bU;
  x ^= x >> 16;
  return x;
}
float rand(uint2 p, uint s) {
  return (hash_u(p.x * 1973u + p.y * 9277u + s * 26699u + 1u) & 0xFFFFFFu) / 16777216.0;
}

float4 from_at(float2 uv) { return From.SampleLevel(LinearSampler, uv, 0); }
float4 to_at(float2 uv) { return To.SampleLevel(LinearSampler, uv, 0); }

// 24 taps spread over a disc. The radius is a fraction of the picture's height.
float4 blur_from(float2 uv, float radius) {
  float4 sum = from_at(uv);
  for (int i = 1; i < 24; ++i) {
    float r = sqrt(i / 24.0) * radius;
    float angle = i * 2.39996323;
    sum += from_at(uv + float2(cos(angle) / aspect, sin(angle)) * r);
  }
  return sum / 24.0;
}
float4 blur_to(float2 uv, float radius) {
  float4 sum = to_at(uv);
  for (int i = 1; i < 24; ++i) {
    float r = sqrt(i / 24.0) * radius;
    float angle = i * 2.39996323;
    sum += to_at(uv + float2(cos(angle) / aspect, sin(angle)) * r);
  }
  return sum / 24.0;
}

float4 TransitionMain(VsOut input) : SV_Target {
  float2 uv = input.uv;
  float p = saturate(progress);
  float q = p * p * (3.0 - 2.0 * p);

  if (mode == 1u) {  // Wipe: a soft edge travels from left to right.
    float edge = 0.08;
    float m = saturate((q * (1.0 + edge) - uv.x) / edge);
    return lerp(from_at(uv), to_at(uv), m);
  }
  if (mode == 2u) {  // Slide: the new picture pushes the old one out to the left.
    if (uv.x < 1.0 - q) return from_at(uv + float2(q, 0));
    return to_at(uv - float2(1.0 - q, 0));
  }
  if (mode == 3u) {  // Zoom: the old picture rushes towards us as the new one settles.
    float2 centred = uv - 0.5;
    float4 a = from_at(0.5 + centred / (1.0 + 0.6 * q));
    float4 b = to_at(0.5 + centred / (1.5 - 0.5 * q));
    return lerp(a, b, q);
  }
  if (mode == 4u) {  // Blur: both pictures blur most in the middle.
    float radius = sin(p * 3.14159265) * 0.035;
    if (radius < 0.0005) return lerp(from_at(uv), to_at(uv), q);
    return lerp(blur_from(uv, radius), blur_to(uv, radius), q);
  }
  if (mode == 5u) {  // Glitch: bands flip to the new picture one by one, sliding and splitting colour.
    uint step_index = seed / 2u;
    uint band = (uint)(uv.y / 0.045);
    bool shown = rand(uint2(band, 5u), 77u) < p;
    float amount = sin(p * 3.14159265);
    float shift = (rand(uint2(band, 11u), step_index) - 0.5) * 0.25 * amount;
    float2 o = float2(shift, 0);
    float4 r, g, b;
    if (shown) { r = to_at(uv + o * 1.25); g = to_at(uv + o); b = to_at(uv + o * 0.75); }
    else { r = from_at(uv + o * 1.25); g = from_at(uv + o); b = from_at(uv + o * 0.75); }
    return float4(r.r, g.g, b.b, max(r.a, max(g.a, b.a)));
  }
  // Flash: cut to the new picture at the midpoint, under a white pulse.
  float4 m = p < 0.5 ? from_at(uv) : to_at(uv);
  float pulse = 1.0 - abs(2.0 * p - 1.0);
  pulse = pulse * pulse;
  return saturate(m + float4(m.a, m.a, m.a, 0) * pulse);
}
)";

struct TransitionConstants {
  float texel[2];
  uint32_t seed;
  float aspect;
  float progress;
  uint32_t mode;
  float padding[2];
};

struct EffectConstants {
  float texel[2];
  uint32_t seed;
  float aspect;
  float a[4];
  float b[4];
};

struct Constants {
  float position_x[4];
  float position_y[4];
  float uv_scale[2];
  float footprint[2];
  float y_offset;
  float y_scale;
  float c_offset;
  float c_scale;
  float r_from_v;
  float g_from_u;
  float g_from_v;
  float b_from_u;
  float opacity;
  float brightness;
  float contrast;
  float saturation;
  float temperature;
  int32_t taps;
  int32_t use_mask;
  float mask_low;
  float mask_uv_scale[2];
  float mask_high;
  float padding;
  float fill[4];
};

void check(HRESULT hr, const char* what) {
  if (FAILED(hr)) throw std::runtime_error(std::string(what) + " failed");
}

ComPtr<ID3DBlob> compile(const char* source, size_t size, const char* entry, const char* target) {
  ComPtr<ID3DBlob> code, errors;
  HRESULT hr = D3DCompile(source, size - 1, nullptr, nullptr, nullptr, entry, target,
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
  if (FAILED(hr)) {
    throw std::runtime_error(errors ? static_cast<const char*>(errors->GetBufferPointer()) : "shader compile failed");
  }
  return code;
}

// Derives the YUV to RGB matrix from the luma weights of the frame's colour standard.
void set_color_matrix(Constants& constants, const AVFrame& frame) {
  double kr = 0.2126, kb = 0.0722;  // BT.709.
  const AVColorSpace space = frame.colorspace;
  const bool is_sd = space == AVCOL_SPC_BT470BG || space == AVCOL_SPC_SMPTE170M ||
                     (space == AVCOL_SPC_UNSPECIFIED && frame.height < 720);
  if (is_sd) {
    kr = 0.299;
    kb = 0.114;
  } else if (space == AVCOL_SPC_BT2020_NCL || space == AVCOL_SPC_BT2020_CL) {
    kr = 0.2627;
    kb = 0.0593;
  }
  const double kg = 1.0 - kr - kb;
  constants.r_from_v = static_cast<float>(2.0 * (1.0 - kr));
  constants.b_from_u = static_cast<float>(2.0 * (1.0 - kb));
  constants.g_from_u = static_cast<float>(-2.0 * (1.0 - kb) * kb / kg);
  constants.g_from_v = static_cast<float>(-2.0 * (1.0 - kr) * kr / kg);

  if (frame.color_range == AVCOL_RANGE_JPEG) {
    constants.y_offset = 0.0f;
    constants.y_scale = 1.0f;
    constants.c_offset = 128.0f / 255.0f;
    constants.c_scale = 1.0f;
  } else {
    constants.y_offset = 16.0f / 255.0f;
    constants.y_scale = 255.0f / 219.0f;
    constants.c_offset = 128.0f / 255.0f;
    constants.c_scale = 255.0f / 224.0f;
  }
}

// Places a picture of this size on the canvas, following the layer's position,
// size and rotation. Screen y runs downwards, and clip space y runs upwards.
void set_placement(Constants& constants, double picture_width, double picture_height, const timeline::Effects& effects,
                   int canvas_width, int canvas_height) {
  const double half_width = picture_width * effects.scale / 2;
  const double half_height = picture_height * effects.scale / 2;
  const double centre_x = canvas_width / 2.0 + effects.x * canvas_width;
  const double centre_y = canvas_height / 2.0 + effects.y * canvas_height;
  const double angle = effects.rotation * kPi / 180.0;
  const double c = std::cos(angle), s = std::sin(angle);

  constants.position_x[0] = static_cast<float>(2.0 / canvas_width * c * half_width);
  constants.position_x[1] = static_cast<float>(-2.0 / canvas_width * s * half_height);
  constants.position_x[2] = static_cast<float>(2.0 * centre_x / canvas_width - 1.0);
  constants.position_y[0] = static_cast<float>(-2.0 / canvas_height * s * half_width);
  constants.position_y[1] = static_cast<float>(-2.0 / canvas_height * c * half_height);
  constants.position_y[2] = static_cast<float>(1.0 - 2.0 * centre_y / canvas_height);
}

}  // namespace

Compositor::Compositor(GpuDevice& gpu) : gpu_(gpu) {
  ID3D11Device* device = gpu_.device();
  ComPtr<ID3DBlob> vs = compile(kLayerShader, sizeof(kLayerShader), "VsMain", "vs_5_0");
  ComPtr<ID3DBlob> video = compile(kLayerShader, sizeof(kLayerShader), "VideoMain", "ps_5_0");
  ComPtr<ID3DBlob> text = compile(kLayerShader, sizeof(kLayerShader), "TextMain", "ps_5_0");
  check(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &layer_vertex_shader_), "CreateVertexShader");
  check(device->CreatePixelShader(video->GetBufferPointer(), video->GetBufferSize(), nullptr, &video_shader_), "CreatePixelShader");
  check(device->CreatePixelShader(text->GetBufferPointer(), text->GetBufferSize(), nullptr, &text_shader_), "CreatePixelShader");
  ComPtr<ID3DBlob> alpha_video = compile(kLayerShader, sizeof(kLayerShader), "AlphaVideoMain", "ps_5_0");
  check(device->CreatePixelShader(alpha_video->GetBufferPointer(), alpha_video->GetBufferSize(), nullptr, &alpha_video_shader_), "CreatePixelShader");

  ComPtr<ID3DBlob> convert_vs = compile(kConvertShader, sizeof(kConvertShader), "VsMain", "vs_5_0");
  ComPtr<ID3DBlob> luma = compile(kConvertShader, sizeof(kConvertShader), "LumaMain", "ps_5_0");
  ComPtr<ID3DBlob> chroma = compile(kConvertShader, sizeof(kConvertShader), "ChromaMain", "ps_5_0");
  check(device->CreateVertexShader(convert_vs->GetBufferPointer(), convert_vs->GetBufferSize(), nullptr, &convert_vertex_shader_), "CreateVertexShader");
  check(device->CreatePixelShader(luma->GetBufferPointer(), luma->GetBufferSize(), nullptr, &luma_shader_), "CreatePixelShader");
  check(device->CreatePixelShader(chroma->GetBufferPointer(), chroma->GetBufferSize(), nullptr, &chroma_shader_), "CreatePixelShader");

  for (const char* name : {"BlurH", "BlurV", "GlowH", "GlowV", "RgbSplit", "Glitch", "Vignette", "Grain"}) {
    ComPtr<ID3DBlob> code = compile(kEffectShader, sizeof(kEffectShader), name, "ps_5_0");
    check(device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &effect_shaders_[name]), "CreatePixelShader");
  }
  {
    ComPtr<ID3DBlob> transition_vs = compile(kTransitionShader, sizeof(kTransitionShader), "VsMain", "vs_5_0");
    ComPtr<ID3DBlob> transition_ps = compile(kTransitionShader, sizeof(kTransitionShader), "TransitionMain", "ps_5_0");
    check(device->CreateVertexShader(transition_vs->GetBufferPointer(), transition_vs->GetBufferSize(), nullptr, &transition_vertex_shader_), "CreateVertexShader");
    check(device->CreatePixelShader(transition_ps->GetBufferPointer(), transition_ps->GetBufferSize(), nullptr, &transition_shader_), "CreatePixelShader");
    D3D11_BUFFER_DESC transition_buffer = {};
    transition_buffer.ByteWidth = sizeof(TransitionConstants);
    transition_buffer.Usage = D3D11_USAGE_DEFAULT;
    transition_buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    check(device->CreateBuffer(&transition_buffer, nullptr, &transition_constants_), "CreateBuffer");
  }
  D3D11_BUFFER_DESC effect_buffer = {};
  effect_buffer.ByteWidth = sizeof(EffectConstants);
  effect_buffer.Usage = D3D11_USAGE_DEFAULT;
  effect_buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  check(device->CreateBuffer(&effect_buffer, nullptr, &effect_constants_), "CreateBuffer");

  D3D11_SAMPLER_DESC sampler = {};
  sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
  sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  sampler.MaxLOD = D3D11_FLOAT32_MAX;
  check(device->CreateSamplerState(&sampler, &sampler_), "CreateSamplerState");

  D3D11_BUFFER_DESC buffer = {};
  buffer.ByteWidth = sizeof(Constants);
  buffer.Usage = D3D11_USAGE_DEFAULT;
  buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  check(device->CreateBuffer(&buffer, nullptr, &constants_), "CreateBuffer");

  // Colours arrive premultiplied, so "over" needs no multiply on the source.
  D3D11_BLEND_DESC blend = {};
  blend.RenderTarget[0].BlendEnable = TRUE;
  blend.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
  blend.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
  blend.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
  blend.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
  blend.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
  blend.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
  blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
  check(device->CreateBlendState(&blend, &over_blend_), "CreateBlendState");

  // The other modes keep the colour premultiplied by alpha, so each one reduces to a blend
  // factor pair. With source s, alpha a and canvas d: screen gives s + d * (1 - s), add gives
  // s + d, and multiply gives s * d + d * (1 - a). Alpha accumulates as for "over".
  blend_states_[0] = over_blend_;
  const D3D11_BLEND source_factor[4] = {D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_DEST_COLOR};
  const D3D11_BLEND dest_factor[4] = {D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_INV_SRC_COLOR, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA};
  for (int mode = 1; mode < 4; ++mode) {
    D3D11_BLEND_DESC desc = blend;
    desc.RenderTarget[0].SrcBlend = source_factor[mode];
    desc.RenderTarget[0].DestBlend = dest_factor[mode];
    check(device->CreateBlendState(&desc, &blend_states_[mode]), "CreateBlendState");
  }

  D3D11_BLEND_DESC replace = {};
  replace.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
  check(device->CreateBlendState(&replace, &replace_blend_), "CreateBlendState");

  D3D11_RASTERIZER_DESC rasterizer = {};
  rasterizer.FillMode = D3D11_FILL_SOLID;
  rasterizer.CullMode = D3D11_CULL_NONE;
  check(device->CreateRasterizerState(&rasterizer, &rasterizer_), "CreateRasterizerState");

  D3D11_DEPTH_STENCIL_DESC depth = {};
  check(device->CreateDepthStencilState(&depth, &depth_), "CreateDepthStencilState");
}

ID3D11ShaderResourceView* Compositor::plane_view(ID3D11Texture2D* texture, UINT slice, int plane, DXGI_FORMAT format) {
  // Each clip has its own surface pool, so don't let views of old pools build up.
  if (views_.size() > kMaxPlaneViews) views_.clear();
  ComPtr<ID3D11ShaderResourceView>& view = views_[{texture, slice, plane}];
  if (!view) {
    D3D11_SHADER_RESOURCE_VIEW_DESC description = {};
    description.Format = format;
    description.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    description.Texture2DArray.MipLevels = 1;
    description.Texture2DArray.FirstArraySlice = slice;
    description.Texture2DArray.ArraySize = 1;
    check(gpu_.device()->CreateShaderResourceView(texture, &description, &view), "CreateShaderResourceView");
  }
  return view.Get();
}

// Text is drawn once into an image the size of the canvas, then reused every frame. A
// caption that highlights words is drawn once per word.
ID3D11ShaderResourceView* Compositor::text_view(const timeline::TextStyle& style, int active_word) {
  if (!style.caption) active_word = -1;
  const std::string key = style.text + '\n' + style.color + '\n' + std::to_string(style.size) + '\n' +
                          std::to_string(width_) + 'x' + std::to_string(height_) + '\n' + std::to_string(active_word) +
                          (active_word >= 0 ? style.highlight_color : std::string());
  if (auto found = text_views_.find(key); found != text_views_.end()) return found->second.Get();
  if (text_views_.size() >= kMaxTextTextures) text_views_.clear();

  QImage image(width_, height_, QImage::Format_RGBA8888_Premultiplied);
  image.fill(Qt::transparent);
  {
    QPainter painter(&image);
    painter.setRenderHint(QPainter::TextAntialiasing);
    QFont font(QStringLiteral("Segoe UI"));
    font.setWeight(style.caption ? QFont::Bold : QFont::DemiBold);
    font.setPixelSize(std::max(1, static_cast<int>(std::round(style.size * height_))));
    painter.setFont(font);
    const QString text = QString::fromStdString(style.text);
    if (style.caption) {
      // Captions sit low in the picture. A dark outline all round keeps the letters
      // readable over bright or busy footage, with a soft shadow beneath it.
      const int margin_x = width_ / 12;
      const int margin_bottom = height_ / 14;
      const QRect area(margin_x, 0, width_ - 2 * margin_x, height_ - margin_bottom);
      QFontMetrics metrics(font);
      const int line_height = metrics.lineSpacing();
      QPainterPath path;
      QPainterPath spoken;  // The highlighted word, drawn again on top in its own colour.
      // Lay the wrapped lines out by hand, word by word, so that the outline follows the
      // same shapes and any one word can be picked out.
      const QStringList words = text.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
      std::vector<std::vector<int>> lines;  // Word indexes on each line.
      {
        QString current;
        for (int i = 0; i < static_cast<int>(words.size()); ++i) {
          const QString candidate = current.isEmpty() ? words[i] : current + QLatin1Char(' ') + words[i];
          if (lines.empty() || (!current.isEmpty() && metrics.horizontalAdvance(candidate) > area.width())) {
            lines.emplace_back();
            current = words[i];
          } else {
            current = candidate;
          }
          lines.back().push_back(i);
        }
      }
      const int first_baseline = area.bottom() - (static_cast<int>(lines.size()) - 1) * line_height - metrics.descent();
      for (size_t line_index = 0; line_index < lines.size(); ++line_index) {
        QString line;
        for (const int i : lines[line_index]) line += (line.isEmpty() ? QString() : QStringLiteral(" ")) + words[i];
        const double left = area.left() + (area.width() - metrics.horizontalAdvance(line)) / 2.0;
        const double baseline = first_baseline + static_cast<double>(line_index) * line_height;
        // Each word starts where the line up to it ends, so the words sit as the whole line would.
        QString before;
        for (const int i : lines[line_index]) {
          if (!before.isEmpty()) before += QLatin1Char(' ');
          const double x = left + metrics.horizontalAdvance(before);
          path.addText(x, baseline, font, words[i]);
          if (i == active_word) spoken.addText(x, baseline, font, words[i]);
          before += words[i];
        }
      }
      const double outline = std::max(2.0, font.pixelSize() / 11.0);
      painter.setRenderHint(QPainter::Antialiasing);
      painter.setPen(Qt::NoPen);
      painter.setBrush(QColor(0, 0, 0, 120));
      painter.drawPath(path.translated(outline * 0.6, outline * 0.9));
      painter.setBrush(Qt::NoBrush);
      painter.setPen(QPen(QColor(0, 0, 0, 255), outline * 2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
      painter.drawPath(path);
      painter.setPen(Qt::NoPen);
      painter.setBrush(QColor(QString::fromStdString(style.color)));
      painter.drawPath(path);
      if (!spoken.isEmpty()) {
        painter.setBrush(QColor(QString::fromStdString(style.highlight_color)));
        painter.drawPath(spoken);
      }
    } else {
      const QRect area(0, 0, width_, height_);
      const int flags = Qt::AlignCenter | Qt::TextWordWrap;
      // A soft shadow keeps text readable over any picture.
      const int shadow = std::max(1, font.pixelSize() / 18);
      painter.setPen(QColor(0, 0, 0, 170));
      painter.drawText(area.translated(shadow, shadow), flags, text);
      painter.setPen(QColor(QString::fromStdString(style.color)));
      painter.drawText(area, flags, text);
    }
  }

  D3D11_TEXTURE2D_DESC description = {};
  description.Width = static_cast<UINT>(width_);
  description.Height = static_cast<UINT>(height_);
  description.MipLevels = 1;
  description.ArraySize = 1;
  description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  description.SampleDesc.Count = 1;
  description.Usage = D3D11_USAGE_IMMUTABLE;
  description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  D3D11_SUBRESOURCE_DATA pixels = {};
  pixels.pSysMem = image.constBits();
  pixels.SysMemPitch = static_cast<UINT>(image.bytesPerLine());
  ComPtr<ID3D11Texture2D> texture;
  check(gpu_.device()->CreateTexture2D(&description, &pixels, &texture), "CreateTexture2D");
  ComPtr<ID3D11ShaderResourceView>& view = text_views_[key];
  check(gpu_.device()->CreateShaderResourceView(texture.Get(), nullptr, &view), "CreateShaderResourceView");
  return view.Get();
}

void Compositor::begin(ID3D11RenderTargetView* target, int width, int height) {
  target_ = target;
  canvas_target_ = target;
  blend_mode_ = 0;
  have_outgoing_ = false;
  width_ = width;
  height_ = height;
  const float black[4] = {0, 0, 0, 1};
  gpu_.lock();
  gpu_.context()->ClearRenderTargetView(target, black);
  gpu_.unlock();
}

ID3D11BlendState* Compositor::blend_state_for_target() const {
  const int mode = target_ == canvas_target_ ? std::clamp(blend_mode_, 0, 3) : 0;
  return blend_states_[mode].Get();
}

void Compositor::set_common_state() {
  ID3D11DeviceContext* context = gpu_.context();
  context->OMSetRenderTargets(1, &target_, nullptr);
  context->OMSetBlendState(blend_state_for_target(), nullptr, 0xFFFFFFFF);
  context->OMSetDepthStencilState(depth_.Get(), 0);
  context->RSSetState(rasterizer_.Get());
  context->IASetInputLayout(nullptr);
  context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
  context->VSSetShader(layer_vertex_shader_.Get(), nullptr, 0);
  context->VSSetConstantBuffers(0, 1, constants_.GetAddressOf());
  context->PSSetConstantBuffers(0, 1, constants_.GetAddressOf());
  context->PSSetSamplers(0, 1, sampler_.GetAddressOf());
  const D3D11_VIEWPORT viewport = {0, 0, static_cast<float>(width_), static_cast<float>(height_), 0, 1};
  context->RSSetViewports(1, &viewport);
}

void Compositor::ensure_scratch() {
  if (scratch_width_ == width_ && scratch_height_ == height_ && scratch_[0].texture) return;
  D3D11_TEXTURE2D_DESC description = {};
  description.Width = static_cast<UINT>(width_);
  description.Height = static_cast<UINT>(height_);
  description.MipLevels = 1;
  description.ArraySize = 1;
  description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  description.SampleDesc.Count = 1;
  description.Usage = D3D11_USAGE_DEFAULT;
  description.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  for (Scratch& scratch : scratch_) {
    scratch = {};
    check(gpu_.device()->CreateTexture2D(&description, nullptr, &scratch.texture), "CreateTexture2D");
    check(gpu_.device()->CreateRenderTargetView(scratch.texture.Get(), nullptr, &scratch.target), "CreateRenderTargetView");
    check(gpu_.device()->CreateShaderResourceView(scratch.texture.Get(), nullptr, &scratch.view), "CreateShaderResourceView");
  }
  scratch_width_ = width_;
  scratch_height_ = height_;
}

void Compositor::begin_effects() {
  ensure_scratch();
  real_target_ = target_;
  target_ = scratch_[0].target.Get();
  const float clear[4] = {0, 0, 0, 0};
  gpu_.lock();
  gpu_.context()->ClearRenderTargetView(target_, clear);
  gpu_.unlock();
}

void Compositor::finish_effects(const timeline::Layer& layer) {
  target_ = real_target_;
  ID3D11DeviceContext* context = gpu_.context();
  int current = 0;

  gpu_.lock();
  context->OMSetBlendState(replace_blend_.Get(), nullptr, 0xFFFFFFFF);
  context->OMSetDepthStencilState(depth_.Get(), 0);
  context->RSSetState(rasterizer_.Get());
  context->IASetInputLayout(nullptr);
  context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  context->VSSetShader(convert_vertex_shader_.Get(), nullptr, 0);
  context->PSSetConstantBuffers(0, 1, effect_constants_.GetAddressOf());
  context->PSSetSamplers(0, 1, sampler_.GetAddressOf());
  const D3D11_VIEWPORT viewport = {0, 0, static_cast<float>(width_), static_cast<float>(height_), 0, 1};
  context->RSSetViewports(1, &viewport);

  // Reads picture `in` (and `extra`, if not negative) and writes picture `out`.
  const auto run = [&](const char* shader, int in, int extra, int out) {
    ID3D11RenderTargetView* target = scratch_[out].target.Get();
    context->OMSetRenderTargets(1, &target, nullptr);
    context->PSSetShader(effect_shaders_.at(shader).Get(), nullptr, 0);
    ID3D11ShaderResourceView* views[2] = {scratch_[in].view.Get(), extra >= 0 ? scratch_[extra].view.Get() : nullptr};
    context->PSSetShaderResources(0, 2, views);
    context->Draw(3, 0);
    ID3D11ShaderResourceView* none[2] = {};
    context->PSSetShaderResources(0, 2, none);
  };

  for (const timeline::Effect& effect : layer.effects.fx) {
    const timeline::EffectInfo* info = timeline::effect_info(effect.id);
    if (!info) continue;
    EffectConstants constants = {};
    constants.texel[0] = 1.0f / static_cast<float>(width_);
    constants.texel[1] = 1.0f / static_cast<float>(height_);
    constants.seed = static_cast<uint32_t>(std::max<int64_t>(layer.frame, 0));
    constants.aspect = static_cast<float>(width_) / static_cast<float>(height_);
    for (size_t i = 0; i < info->params.size() && i < 8; ++i) {
      const float value = static_cast<float>(timeline::effect_value(effect, info->params[i].name));
      (i < 4 ? constants.a[i] : constants.b[i - 4]) = value;
    }
    context->UpdateSubresource(effect_constants_.Get(), 0, nullptr, &constants, 0, 0);

    const int first = (current + 1) % 3;
    const int second = (current + 2) % 3;
    const std::string id = effect.id;
    if (id == "blur") {
      run("BlurH", current, -1, first);
      run("BlurV", first, -1, second);
      current = second;
    } else if (id == "glow") {
      run("GlowH", current, -1, first);
      run("GlowV", first, current, second);
      current = second;
    } else {
      const char* shader = id == "rgb_split" ? "RgbSplit" : id == "glitch" ? "Glitch" : id == "vignette" ? "Vignette" : "Grain";
      run(shader, current, -1, first);
      current = first;
    }
  }
  ID3D11RenderTargetView* no_target = nullptr;
  context->OMSetRenderTargets(1, &no_target, nullptr);
  gpu_.unlock();

  // The layer's opacity applies once, to the finished picture, like any other layer.
  timeline::Layer shown = layer;
  shown.effects = {};
  draw_picture(scratch_[current].view.Get(), width_, height_, shown);
}

// Layers of a shader transition are drawn into hold pictures instead of the canvas, and the
// pair is mixed once the incoming one is done. These run on either side of the normal draw.
bool Compositor::begin_transition_layer(const timeline::Layer& layer) {
  if (layer.transition_role == 1) {
    ensure_hold();
    have_outgoing_ = false;
    hold_target(0);
    return true;
  }
  if (layer.transition_role == 2 && have_outgoing_) {
    hold_target(1);
    return true;
  }
  return false;
}

void Compositor::hold_target(int which) {
  real_hold_target_ = target_;
  target_ = hold_[which].target.Get();
  const float clear[4] = {0, 0, 0, 0};
  gpu_.lock();
  gpu_.context()->ClearRenderTargetView(target_, clear);
  gpu_.unlock();
}

void Compositor::end_transition_layer(const timeline::Layer& layer) {
  target_ = real_hold_target_;
  if (layer.transition_role == 1) {
    have_outgoing_ = true;
    return;
  }
  have_outgoing_ = false;

  TransitionConstants constants = {};
  constants.texel[0] = 1.0f / static_cast<float>(width_);
  constants.texel[1] = 1.0f / static_cast<float>(height_);
  constants.seed = static_cast<uint32_t>(std::max<int64_t>(layer.frame, 0));
  constants.aspect = static_cast<float>(width_) / static_cast<float>(height_);
  constants.progress = static_cast<float>(layer.transition_progress);
  constants.mode = static_cast<uint32_t>(layer.transition_mode);

  ID3D11DeviceContext* context = gpu_.context();
  gpu_.lock();
  context->UpdateSubresource(transition_constants_.Get(), 0, nullptr, &constants, 0, 0);
  context->OMSetRenderTargets(1, &target_, nullptr);
  context->OMSetBlendState(blend_state_for_target(), nullptr, 0xFFFFFFFF);
  context->OMSetDepthStencilState(depth_.Get(), 0);
  context->RSSetState(rasterizer_.Get());
  context->IASetInputLayout(nullptr);
  context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  context->VSSetShader(transition_vertex_shader_.Get(), nullptr, 0);
  context->PSSetShader(transition_shader_.Get(), nullptr, 0);
  context->PSSetConstantBuffers(0, 1, transition_constants_.GetAddressOf());
  context->PSSetSamplers(0, 1, sampler_.GetAddressOf());
  const D3D11_VIEWPORT viewport = {0, 0, static_cast<float>(width_), static_cast<float>(height_), 0, 1};
  context->RSSetViewports(1, &viewport);
  ID3D11ShaderResourceView* views[2] = {hold_[0].view.Get(), hold_[1].view.Get()};
  context->PSSetShaderResources(0, 2, views);
  context->Draw(3, 0);
  ID3D11ShaderResourceView* none[2] = {};
  context->PSSetShaderResources(0, 2, none);
  ID3D11RenderTargetView* no_target = nullptr;
  context->OMSetRenderTargets(1, &no_target, nullptr);
  gpu_.unlock();
}

void Compositor::ensure_hold() {
  if (hold_width_ == width_ && hold_height_ == height_ && hold_[0].texture) return;
  D3D11_TEXTURE2D_DESC description = {};
  description.Width = static_cast<UINT>(width_);
  description.Height = static_cast<UINT>(height_);
  description.MipLevels = 1;
  description.ArraySize = 1;
  description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  description.SampleDesc.Count = 1;
  description.Usage = D3D11_USAGE_DEFAULT;
  description.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  for (Scratch& hold : hold_) {
    hold = {};
    check(gpu_.device()->CreateTexture2D(&description, nullptr, &hold.texture), "CreateTexture2D");
    check(gpu_.device()->CreateRenderTargetView(hold.texture.Get(), nullptr, &hold.target), "CreateRenderTargetView");
    check(gpu_.device()->CreateShaderResourceView(hold.texture.Get(), nullptr, &hold.view), "CreateShaderResourceView");
  }
  hold_width_ = width_;
  hold_height_ = height_;
}

void Compositor::draw_video(const AVFrame& frame, const timeline::Layer& layer, const AVFrame* mask) {
  blend_mode_ = timeline::blend_index(layer.effects.blend);
  const bool held = begin_transition_layer(layer);
  draw_video_with_effects(frame, layer, mask);
  if (held) end_transition_layer(layer);
}

void Compositor::draw_text(const timeline::Layer& layer) {
  if (layer.text.text.empty()) return;
  blend_mode_ = timeline::blend_index(layer.effects.blend);
  const bool held = begin_transition_layer(layer);
  draw_text_with_effects(layer);
  if (held) end_transition_layer(layer);
}

void Compositor::draw_image(const timeline::Layer& layer) {
  blend_mode_ = timeline::blend_index(layer.effects.blend);
  const bool held = begin_transition_layer(layer);
  draw_image_with_effects(layer);
  if (held) end_transition_layer(layer);
}

void Compositor::draw_video_with_effects(const AVFrame& frame, const timeline::Layer& layer, const AVFrame* mask) {
  if (layer.effects.fx.empty()) {
    draw_video_impl(frame, layer, mask);
    return;
  }
  timeline::Layer plain = layer;
  plain.opacity = 1;
  begin_effects();
  draw_video_impl(frame, plain, mask);
  finish_effects(layer);
}

void Compositor::draw_text_with_effects(const timeline::Layer& layer) {
  if (layer.effects.fx.empty()) {
    draw_text_impl(layer);
    return;
  }
  timeline::Layer plain = layer;
  plain.opacity = 1;
  begin_effects();
  draw_text_impl(plain);
  finish_effects(layer);
}

void Compositor::draw_image_with_effects(const timeline::Layer& layer) {
  if (layer.effects.fx.empty()) {
    draw_image_impl(layer);
    return;
  }
  timeline::Layer plain = layer;
  plain.opacity = 1;
  begin_effects();
  draw_image_impl(plain);
  finish_effects(layer);
}

// Pictures from the software decoder (transparent video) arrive as premultiplied RGBA in system
// memory. They are uploaded to one reusable texture and drawn like a photo.
void Compositor::draw_software_frame(const AVFrame& frame, const timeline::Layer& layer) {
  if (!software_view_ || software_width_ != frame.width || software_height_ != frame.height) {
    D3D11_TEXTURE2D_DESC description = {};
    description.Width = static_cast<UINT>(frame.width);
    description.Height = static_cast<UINT>(frame.height);
    description.MipLevels = 1;
    description.ArraySize = 1;
    description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    description.SampleDesc.Count = 1;
    description.Usage = D3D11_USAGE_DEFAULT;
    description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    software_view_.Reset();
    software_texture_.Reset();
    check(gpu_.device()->CreateTexture2D(&description, nullptr, &software_texture_), "CreateTexture2D");
    check(gpu_.device()->CreateShaderResourceView(software_texture_.Get(), nullptr, &software_view_), "CreateShaderResourceView");
    software_width_ = frame.width;
    software_height_ = frame.height;
  }
  gpu_.lock();
  gpu_.context()->UpdateSubresource(software_texture_.Get(), 0, nullptr, frame.data[0], static_cast<UINT>(frame.linesize[0]), 0);
  gpu_.unlock();
  const double fit = std::min(static_cast<double>(width_) / frame.width, static_cast<double>(height_) / frame.height);
  draw_picture(software_view_.Get(), frame.width * fit, frame.height * fit, layer, true);
}

void Compositor::draw_video_impl(const AVFrame& frame, const timeline::Layer& layer, const AVFrame* mask) {
  if (frame.format == AV_PIX_FMT_RGBA) {
    draw_software_frame(frame, layer);
    return;
  }
  auto* texture = reinterpret_cast<ID3D11Texture2D*>(frame.data[0]);
  const UINT slice = static_cast<UINT>(reinterpret_cast<intptr_t>(frame.data[1]));
  D3D11_TEXTURE2D_DESC texture_description;
  texture->GetDesc(&texture_description);
  const bool ten_bit = texture_description.Format == DXGI_FORMAT_P010;

  // Fit the whole picture inside the canvas, leaving black bars if the shapes differ.
  const double fit = std::min(static_cast<double>(width_) / frame.width, static_cast<double>(height_) / frame.height);
  const double picture_width = frame.width * fit;
  const double picture_height = frame.height * fit;
  const double scale = std::max(layer.effects.scale, 0.001);

  Constants constants = {};
  set_placement(constants, picture_width, picture_height, layer.effects, width_, height_);
  constants.uv_scale[0] = static_cast<float>(frame.width) / static_cast<float>(texture_description.Width);
  constants.uv_scale[1] = static_cast<float>(frame.height) / static_cast<float>(texture_description.Height);
  constants.footprint[0] = static_cast<float>(constants.uv_scale[0] / (picture_width * scale));
  constants.footprint[1] = static_cast<float>(constants.uv_scale[1] / (picture_height * scale));
  constants.taps = std::clamp(static_cast<int>(std::ceil(1.0 / (fit * scale))), 1, 4);
  constants.opacity = static_cast<float>(layer.opacity);
  constants.brightness = static_cast<float>(layer.effects.brightness);
  constants.contrast = static_cast<float>(layer.effects.contrast);
  constants.saturation = static_cast<float>(layer.effects.saturation);
  constants.temperature = static_cast<float>(layer.effects.temperature);
  set_color_matrix(constants, frame);

  ID3D11ShaderResourceView* mask_view = nullptr;
  if (mask) {
    auto* mask_texture = reinterpret_cast<ID3D11Texture2D*>(mask->data[0]);
    const UINT mask_slice = static_cast<UINT>(reinterpret_cast<intptr_t>(mask->data[1]));
    D3D11_TEXTURE2D_DESC mask_description;
    mask_texture->GetDesc(&mask_description);
    mask_view = plane_view(mask_texture, mask_slice, 0, DXGI_FORMAT_R8_UNORM);
    constants.use_mask = 1;
    constants.mask_uv_scale[0] = static_cast<float>(mask->width) / static_cast<float>(mask_description.Width);
    constants.mask_uv_scale[1] = static_cast<float>(mask->height) / static_cast<float>(mask_description.Height);
    // Tightening raises the point where a pixel counts as background, which removes
    // the faint halo that can follow a subject, and hardens the edge a little.
    const double tighten = std::clamp(layer.effects.edge_tighten, 0.0, 1.0);
    constants.mask_low = static_cast<float>(0.6 * tighten);
    constants.mask_high = static_cast<float>(1.0 - 0.2 * tighten);
    if (!layer.effects.background_color.empty()) {
      const QColor color(QString::fromStdString(layer.effects.background_color));
      constants.fill[0] = color.redF();
      constants.fill[1] = color.greenF();
      constants.fill[2] = color.blueF();
      constants.fill[3] = 1.0f;
    }
  }

  ID3D11DeviceContext* context = gpu_.context();
  gpu_.lock();
  context->UpdateSubresource(constants_.Get(), 0, nullptr, &constants, 0, 0);
  set_common_state();
  context->PSSetShader(video_shader_.Get(), nullptr, 0);
  ID3D11ShaderResourceView* planes[2] = {
      plane_view(texture, slice, 0, ten_bit ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM),
      plane_view(texture, slice, 1, ten_bit ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM)};
  context->PSSetShaderResources(0, 2, planes);
  context->PSSetShaderResources(2, 1, &mask_view);
  context->Draw(4, 0);
  ID3D11ShaderResourceView* no_planes[3] = {};
  context->PSSetShaderResources(0, 3, no_planes);
  gpu_.unlock();
}

void Compositor::draw_text_impl(const timeline::Layer& layer) {
  draw_picture(text_view(layer.text, layer.active_word), width_, height_, layer);
}

void Compositor::draw_image_impl(const timeline::Layer& layer) {
  auto found = images_.find(layer.path);
  if (found == images_.end()) {
    if (images_.size() >= kMaxImages) images_.clear();
    LoadedImage loaded;
    const QImage image = load_still_image(QString::fromStdString(layer.path));
    if (!image.isNull()) {
      D3D11_TEXTURE2D_DESC description = {};
      description.Width = static_cast<UINT>(image.width());
      description.Height = static_cast<UINT>(image.height());
      description.MipLevels = 0;  // A full chain of smaller copies.
      description.ArraySize = 1;
      description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      description.SampleDesc.Count = 1;
      description.Usage = D3D11_USAGE_DEFAULT;
      description.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
      description.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
      ComPtr<ID3D11Texture2D> texture;
      check(gpu_.device()->CreateTexture2D(&description, nullptr, &texture), "CreateTexture2D");
      check(gpu_.device()->CreateShaderResourceView(texture.Get(), nullptr, &loaded.view), "CreateShaderResourceView");
      gpu_.lock();
      gpu_.context()->UpdateSubresource(texture.Get(), 0, nullptr, image.constBits(), static_cast<UINT>(image.bytesPerLine()), 0);
      gpu_.context()->GenerateMips(loaded.view.Get());
      gpu_.unlock();
      loaded.width = image.width();
      loaded.height = image.height();
    }
    found = images_.emplace(layer.path, std::move(loaded)).first;
  }
  if (!found->second.view) return;
  // Fit the whole photo inside the canvas, as for video.
  const double fit = std::min(static_cast<double>(width_) / found->second.width, static_cast<double>(height_) / found->second.height);
  draw_picture(found->second.view.Get(), found->second.width * fit, found->second.height * fit, layer);
}

void Compositor::draw_picture(ID3D11ShaderResourceView* picture, double width, double height, const timeline::Layer& layer,
                              bool adjust_colour) {
  Constants constants = {};
  set_placement(constants, width, height, layer.effects, width_, height_);
  constants.opacity = static_cast<float>(layer.opacity);
  if (adjust_colour) {
    constants.brightness = static_cast<float>(layer.effects.brightness);
    constants.contrast = static_cast<float>(layer.effects.contrast);
    constants.saturation = static_cast<float>(layer.effects.saturation);
    constants.temperature = static_cast<float>(layer.effects.temperature);
  }

  ID3D11DeviceContext* context = gpu_.context();
  gpu_.lock();
  context->UpdateSubresource(constants_.Get(), 0, nullptr, &constants, 0, 0);
  set_common_state();
  context->PSSetShader(adjust_colour ? alpha_video_shader_.Get() : text_shader_.Get(), nullptr, 0);
  context->PSSetShaderResources(0, 1, &picture);
  context->Draw(4, 0);
  ID3D11ShaderResourceView* no_picture = nullptr;
  context->PSSetShaderResources(0, 1, &no_picture);
  gpu_.unlock();
}

void Compositor::convert_to_nv12(ID3D11ShaderResourceView* source, ID3D11RenderTargetView* luma, ID3D11RenderTargetView* chroma,
                                 int width, int height) {
  ID3D11DeviceContext* context = gpu_.context();
  gpu_.lock();
  context->OMSetBlendState(replace_blend_.Get(), nullptr, 0xFFFFFFFF);
  context->OMSetDepthStencilState(depth_.Get(), 0);
  context->RSSetState(rasterizer_.Get());
  context->IASetInputLayout(nullptr);
  context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  context->VSSetShader(convert_vertex_shader_.Get(), nullptr, 0);
  context->PSSetSamplers(0, 1, sampler_.GetAddressOf());

  context->OMSetRenderTargets(1, &luma, nullptr);
  context->PSSetShader(luma_shader_.Get(), nullptr, 0);
  context->PSSetShaderResources(0, 1, &source);
  const D3D11_VIEWPORT luma_view = {0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1};
  context->RSSetViewports(1, &luma_view);
  context->Draw(3, 0);

  context->OMSetRenderTargets(1, &chroma, nullptr);
  context->PSSetShader(chroma_shader_.Get(), nullptr, 0);
  const D3D11_VIEWPORT chroma_view = {0, 0, static_cast<float>(width / 2), static_cast<float>(height / 2), 0, 1};
  context->RSSetViewports(1, &chroma_view);
  context->Draw(3, 0);

  ID3D11ShaderResourceView* no_source = nullptr;
  context->PSSetShaderResources(0, 1, &no_source);
  ID3D11RenderTargetView* no_target = nullptr;
  context->OMSetRenderTargets(1, &no_target, nullptr);
  gpu_.unlock();
}
