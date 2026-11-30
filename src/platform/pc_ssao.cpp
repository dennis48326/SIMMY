// PC graphics mod: screen-space ambient occlusion (ssao=off|low|medium|high, F1 menu, SimmyLauncher).
//
// Corners, the floor under furniture, the gaps between objects and the creases of the sims get the soft
// contact shadow they never had on the GameCube. It is applied to each player's 3D view right after the
// lot is drawn (ELiveMode::DrawMain), before the letterbox, bloom, motion blur and the HUD, so menus and
// the 2D interface are never darkened.
//
// How: aurora snapshots the EFB depth (resolve_pass), an encoder task computes the occlusion from it into
// a texture of its own (half the view's resolution at low and medium, full at high; a scalable ambient
// obscurance estimate, McGuire et al. 2012, with view-space positions rebuilt from the depth and the
// view's own GX projection and viewport), and a custom draw multiplies the view by it, with a 4x4
// depth-aware blur that keeps the shading off the far side of edges.
//
// Rendering only: nothing here touches game state, so the determinism hash and network play are the
// same with it on or off. Off (the default) does no work at all.
#include "simmy/platform.hpp"
#include "pc_settings.hpp"

#include <aurora/gfx.hpp>
#include <dolphin/gx.h>
#include <webgpu/webgpu_cpp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace simmy {
namespace {

// The view's GX perspective projection and viewport as last applied (ssao_note_projection).
struct ViewParams {
  bool valid = false;
  float proj[7] = {};  // GXGetProjectionv
  float vp[6] = {};    // GXGetViewportv (logical EFB units)
};
ViewParams g_lastPersp;

struct Params {  // the shaders' uniform block (5 x vec4)
  float vp[4];     // the view in depth-texture pixels: x, y, w, h
  float proj[4];   // m00, m02, m11, m12
  float depth[4];  // A, B, stored-depth offset, stored-depth range (view z = B / (ndc - A))
  float ao[4];     // radius (world units), intensity, bias, pixels per world unit at distance 1
  float size[4];   // AO texture w, h, samples, AO texels per depth pixel (0.5 or 1)
  float misc[4];   // debug view (SIMMY_SSAO_DEBUG: 1 occlusion, 2 depth, 3 normals), -, -, -
};
static_assert(sizeof(Params) == 96);

struct TaskPayload {
  WGPUTextureView depth;  // a reference of its own (released by the composite draw)
  uint32_t slot;
  uint32_t aoW, aoH;
  Params p;
};
struct DrawPayload {
  uint32_t slot;
  uint32_t pad;
};
static_assert(sizeof(TaskPayload) <= aurora::gfx::InlineDrawPayloadSize);

constexpr int kSlots = 6;  // views per frame (four players' windows, with room to spare)

// Render-worker state.
struct Slot {
  wgpu::Texture ao;
  wgpu::TextureView aoView;
  uint32_t w = 0, h = 0;
  wgpu::Buffer uniforms;
  WGPUTextureView depth = nullptr;  // this frame's depth snapshot (owned reference)
  Params p{};
  bool ready = false;
};
struct Gpu {
  bool init = false, failed = false;
  wgpu::ShaderModule module;
  wgpu::BindGroupLayout aoLayout, compLayout;
  wgpu::RenderPipeline aoPipeline;
  uint64_t compKey = 0;
  bool compKeySet = false;
  wgpu::RenderPipeline compPipeline;
  std::array<Slot, kSlots> slots;
};
Gpu g_gpu;

aurora::gfx::EncoderTaskId g_task = 0;
aurora::gfx::DrawTypeId g_draw = 0;
int g_slotNext = 0;
uint32_t g_frame = 0xffffffffu;
bool g_warned = false;

const char* const kShader = R"(
struct U {
  vp: vec4f,
  proj: vec4f,
  depth: vec4f,
  ao: vec4f,
  size: vec4f,
  misc: vec4f,
};
@group(0) @binding(0) var depthTex: texture_2d<f32>;
@group(0) @binding(1) var<uniform> u: U;
@group(0) @binding(2) var aoTex: texture_2d<f32>;

struct VOut { @builtin(position) pos: vec4f };

@vertex fn vs(@builtin(vertex_index) i: u32) -> VOut {
  let xy = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
  var o: VOut;
  o.pos = vec4f(xy * 2.0 - 1.0, 0.0, 1.0);
  return o;
}

fn ndcDepth(p: vec2i) -> f32 {
  let d = textureLoad(depthTex, p, 0).r;
  return (d - u.depth.z) / u.depth.w;
}
fn isBackground(n: f32) -> bool { return n <= 1e-6; }
fn viewZ(n: f32) -> f32 { return u.depth.y / (n - u.depth.x); }  // negative: in front of the camera

fn clampToView(p: vec2i) -> vec2i {
  let lo = vec2i(u.vp.xy);
  let hi = lo + vec2i(u.vp.zw) - vec2i(1, 1);
  return clamp(p, lo, hi);
}

fn posAt(p: vec2i, n: f32) -> vec3f {
  let z = viewZ(n);
  let uv = (vec2f(p) + 0.5 - u.vp.xy) / u.vp.zw;
  let ndc = vec2f(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
  return vec3f(-z * (ndc.x + u.proj.y) / u.proj.x, -z * (ndc.y + u.proj.w) / u.proj.z, z);
}
fn posAtPixel(p: vec2i) -> vec3f { return posAt(p, ndcDepth(p)); }

// The occlusion of one view pixel (texel q of the AO texture).
@fragment fn aoMain(@builtin(position) fragPos: vec4f) -> @location(0) vec4f {
  let q = vec2i(fragPos.xy);
  let c = clampToView(vec2i(u.vp.xy) + vec2i((vec2f(q) + 0.5) / u.size.w));
  let n0 = ndcDepth(c);
  if (isBackground(n0)) { return vec4f(1.0); }
  let P = posAt(c, n0);

  // The surface normal from the neighbours on the nearer side (no smearing across edges).
  let r = posAtPixel(clampToView(c + vec2i(1, 0)));
  let l = posAtPixel(clampToView(c - vec2i(1, 0)));
  let t = posAtPixel(clampToView(c + vec2i(0, 1)));
  let b = posAtPixel(clampToView(c - vec2i(0, 1)));
  var dx = r - P;
  if (abs(l.z - P.z) < abs(r.z - P.z)) { dx = P - l; }
  var dy = t - P;
  if (abs(b.z - P.z) < abs(t.z - P.z)) { dy = P - b; }
  var N = normalize(cross(dx, dy));
  if (dot(N, -P) < 0.0) { N = -N; }

  let radius = u.ao.x;
  let radiusPx = min(radius * u.ao.w / -P.z, u.vp.w * 0.25);
  if (radiusPx < 1.5) { return vec4f(1.0); }

  // Per-texel rotation of the sample spiral from a 4x4 pattern: the composite's 4x4 blur sees every
  // rotation once, so the pattern averages out instead of showing as grain.
  let k = vec2u(q) & vec2u(3u, 3u);
  let idx = f32((k.x * 4u + k.y * 5u + (k.y & 1u) * 2u) & 15u);
  let phi = 6.2831853 * (idx + 0.5) / 16.0;
  let jitter = f32((k.x + k.y * 2u) & 3u) * 0.25;
  let samples = i32(u.size.z);
  let r2 = radius * radius;
  // Depth precision falls with distance: so does what counts as a real occluder.
  let bias = u.ao.z + 0.004 * -P.z;
  var sum = 0.0;
  for (var i = 0; i < samples; i = i + 1) {
    let alpha = (f32(i) + 0.25 + 0.5 * jitter) / f32(samples);
    let angle = alpha * 43.9822972 + phi;  // 7 turns
    let off = vec2f(cos(angle), sin(angle)) * (alpha * radiusPx);
    let sp = clampToView(c + vec2i(round(off)));
    let ns = ndcDepth(sp);
    if (isBackground(ns)) { continue; }
    let v = posAt(sp, ns) - P;
    let vv = dot(v, v);
    let vn = dot(v, N);
    let f = max(r2 - vv, 0.0);
    sum = sum + f * f * f * max((vn - bias) / (0.01 * r2 + vv), 0.0);
  }
  let r6 = r2 * r2 * r2;
  var a = max(0.0, 1.0 - sum * u.ao.y * (5.0 / (r6 * f32(samples))));
  // Never fully black: deep creases (a sim's arm against the body) stay readable.
  a = 0.3 + 0.7 * a;
  return vec4f(a, a, a, 1.0);
}

// The view multiplied by the occlusion, blurred 4x4 with weights that fall off with depth difference.
@fragment fn compMain(@builtin(position) fragPos: vec4f) -> @location(0) vec4f {
  let c = clampToView(vec2i(fragPos.xy));
  let n0 = ndcDepth(c);
  if (isBackground(n0)) { return vec4f(1.0); }
  let z0 = viewZ(n0);
  let aoSize = vec2i(u.size.xy);
  let qf = (vec2f(c) + 0.5 - u.vp.xy) * u.size.w - 0.5;
  let base = vec2i(floor(qf)) - vec2i(1, 1);
  var acc = 0.0;
  var wsum = 0.0;
  for (var y = 0; y < 4; y = y + 1) {
    for (var x = 0; x < 4; x = x + 1) {
      let q = clamp(base + vec2i(x, y), vec2i(0, 0), aoSize - vec2i(1, 1));
      let p = clampToView(vec2i(u.vp.xy) + vec2i((vec2f(q) + 0.5) / u.size.w));
      let ns = ndcDepth(p);
      var zs = z0 * 4.0;
      if (!isBackground(ns)) { zs = viewZ(ns); }
      let dz = abs(zs - z0) / max(-z0, 1e-4);
      let d = vec2f(q) + 0.5 - (qf + 0.5);
      let w = exp(-dot(d, d) * 0.35) * exp(-dz * 60.0) + 1e-5;
      acc = acc + textureLoad(aoTex, q, 0).r * w;
      wsum = wsum + w;
    }
  }
  let a = acc / wsum;
  if (u.misc.x > 1.5) {
    let P = posAt(c, n0);
    if (u.misc.x > 2.5) {
      let r = posAtPixel(clampToView(c + vec2i(1, 0)));
      let t = posAtPixel(clampToView(c + vec2i(0, 1)));
      let N = normalize(cross(r - P, t - P));
      return vec4f(N * 0.5 + 0.5, 1.0);
    }
    let v = fract(-P.z / 4.0);
    return vec4f(v, v, v, 1.0);
  }
  return vec4f(a, a, a, 1.0);
}
)";

bool InitGpu(const wgpu::Device& device) {
  if (g_gpu.init) return !g_gpu.failed;
  g_gpu.init = true;
  wgpu::ShaderSourceWGSL wgsl{};
  wgsl.code = kShader;
  wgpu::ShaderModuleDescriptor smd{};
  smd.nextInChain = &wgsl;
  smd.label = "simmy ssao";
  g_gpu.module = device.CreateShaderModule(&smd);

  auto entry = [](uint32_t binding, wgpu::ShaderStage vis) {
    wgpu::BindGroupLayoutEntry e{};
    e.binding = binding;
    e.visibility = vis;
    return e;
  };
  std::array<wgpu::BindGroupLayoutEntry, 3> entries{};
  entries[0] = entry(0, wgpu::ShaderStage::Fragment);
  entries[0].texture.sampleType = wgpu::TextureSampleType::UnfilterableFloat;
  entries[0].texture.viewDimension = wgpu::TextureViewDimension::e2D;
  entries[1] = entry(1, wgpu::ShaderStage::Fragment);
  entries[1].buffer.type = wgpu::BufferBindingType::Uniform;
  entries[1].buffer.minBindingSize = sizeof(Params);
  entries[2] = entry(2, wgpu::ShaderStage::Fragment);
  entries[2].texture.sampleType = wgpu::TextureSampleType::UnfilterableFloat;
  entries[2].texture.viewDimension = wgpu::TextureViewDimension::e2D;

  wgpu::BindGroupLayoutDescriptor bld{};
  bld.entryCount = 2;
  bld.entries = entries.data();
  g_gpu.aoLayout = device.CreateBindGroupLayout(&bld);
  bld.entryCount = 3;
  g_gpu.compLayout = device.CreateBindGroupLayout(&bld);

  wgpu::PipelineLayoutDescriptor pld{};
  pld.bindGroupLayoutCount = 1;
  pld.bindGroupLayouts = &g_gpu.aoLayout;
  const wgpu::PipelineLayout aoPl = device.CreatePipelineLayout(&pld);

  wgpu::ColorTargetState target{};
  target.format = wgpu::TextureFormat::R8Unorm;
  wgpu::FragmentState fs{};
  fs.module = g_gpu.module;
  fs.entryPoint = "aoMain";
  fs.targetCount = 1;
  fs.targets = &target;
  wgpu::RenderPipelineDescriptor rpd{};
  rpd.label = "simmy ssao occlusion";
  rpd.layout = aoPl;
  rpd.vertex.module = g_gpu.module;
  rpd.vertex.entryPoint = "vs";
  rpd.fragment = &fs;
  g_gpu.aoPipeline = device.CreateRenderPipeline(&rpd);
  g_gpu.failed = !g_gpu.aoPipeline;
  if (g_gpu.failed) std::fprintf(stderr, "[ssao] could not create the occlusion pipeline: off\n");
  return !g_gpu.failed;
}

wgpu::RenderPipeline CompositePipeline(const wgpu::Device& device, const aurora::gfx::RenderTargetLayout& layout) {
  static const bool debug = std::getenv("SIMMY_SSAO_DEBUG") && *std::getenv("SIMMY_SSAO_DEBUG") != '0';
  if (g_gpu.compKeySet && g_gpu.compKey == layout.key && g_gpu.compPipeline) return g_gpu.compPipeline;
  wgpu::PipelineLayoutDescriptor pld{};
  pld.bindGroupLayoutCount = 1;
  pld.bindGroupLayouts = &g_gpu.compLayout;
  const wgpu::PipelineLayout pl = device.CreatePipelineLayout(&pld);

  // Colour multiplied by the shader's output; alpha and any other attachment (normals) untouched.
  wgpu::BlendState blend{};
  blend.color.srcFactor = wgpu::BlendFactor::Dst;
  blend.color.dstFactor = wgpu::BlendFactor::Zero;
  blend.color.operation = wgpu::BlendOperation::Add;
  blend.alpha.srcFactor = wgpu::BlendFactor::Zero;
  blend.alpha.dstFactor = wgpu::BlendFactor::One;
  blend.alpha.operation = wgpu::BlendOperation::Add;
  std::array<wgpu::ColorTargetState, aurora::gfx::MaxColorAttachments> targets{};
  const uint32_t count = std::max(1u, layout.colorAttachmentCount);
  for (uint32_t i = 0; i < count; ++i) {
    targets[i].format = layout.colorAttachments[i].format;
    if (i == aurora::gfx::SceneColorAttachmentIndex) {
      targets[i].blend = debug ? nullptr : &blend;
      targets[i].writeMask = wgpu::ColorWriteMask::Red | wgpu::ColorWriteMask::Green | wgpu::ColorWriteMask::Blue;
    } else {
      targets[i].writeMask = wgpu::ColorWriteMask::None;
    }
  }
  wgpu::FragmentState fs{};
  fs.module = g_gpu.module;
  fs.entryPoint = "compMain";
  fs.targetCount = count;
  fs.targets = targets.data();
  wgpu::DepthStencilState ds{};
  ds.format = layout.depthStencilFormat;
  ds.depthWriteEnabled = wgpu::OptionalBool::False;
  ds.depthCompare = wgpu::CompareFunction::Always;
  wgpu::RenderPipelineDescriptor rpd{};
  rpd.label = "simmy ssao composite";
  rpd.layout = pl;
  rpd.vertex.module = g_gpu.module;
  rpd.vertex.entryPoint = "vs";
  rpd.fragment = &fs;
  if (layout.depthStencilFormat != wgpu::TextureFormat::Undefined) rpd.depthStencil = &ds;
  rpd.multisample.count = std::max(1u, layout.sampleCount);
  g_gpu.compPipeline = device.CreateRenderPipeline(&rpd);
  g_gpu.compKey = layout.key;
  g_gpu.compKeySet = true;
  return g_gpu.compPipeline;
}

// Render worker: the occlusion of one view into its slot's texture.
void TaskEncode(const aurora::gfx::EncoderTaskContext& ctx, const wgpu::CommandEncoder& cmd, const void* payload, size_t,
                void*) {
  TaskPayload t;
  std::memcpy(&t, payload, sizeof t);
  Slot& s = g_gpu.slots[t.slot % kSlots];
  if (s.depth) wgpuTextureViewRelease(s.depth);  // a previous frame's, never composited
  s.depth = t.depth;
  s.ready = false;
  if (!InitGpu(ctx.device) || !t.depth) return;
  if (!s.ao || s.w != t.aoW || s.h != t.aoH) {
    wgpu::TextureDescriptor td{};
    td.label = "simmy ssao";
    td.size = {t.aoW, t.aoH, 1};
    td.format = wgpu::TextureFormat::R8Unorm;
    td.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding;
    s.ao = ctx.device.CreateTexture(&td);
    s.aoView = s.ao.CreateView();
    s.w = t.aoW, s.h = t.aoH;
  }
  if (!s.uniforms) {
    wgpu::BufferDescriptor bd{};
    bd.label = "simmy ssao params";
    bd.size = sizeof(Params);
    bd.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
    s.uniforms = ctx.device.CreateBuffer(&bd);
  }
  s.p = t.p;
  ctx.queue.WriteBuffer(s.uniforms, 0, &s.p, sizeof s.p);

  std::array<wgpu::BindGroupEntry, 2> be{};
  be[0].binding = 0;
  be[0].textureView = wgpu::TextureView(t.depth);
  be[1].binding = 1;
  be[1].buffer = s.uniforms;
  be[1].size = sizeof(Params);
  wgpu::BindGroupDescriptor bgd{};
  bgd.layout = g_gpu.aoLayout;
  bgd.entryCount = 2;
  bgd.entries = be.data();
  const wgpu::BindGroup bg = ctx.device.CreateBindGroup(&bgd);

  wgpu::RenderPassColorAttachment ca{};
  ca.view = s.aoView;
  ca.loadOp = wgpu::LoadOp::Clear;
  ca.storeOp = wgpu::StoreOp::Store;
  ca.clearValue = {1.0, 1.0, 1.0, 1.0};
  wgpu::RenderPassDescriptor rp{};
  rp.label = "simmy ssao occlusion";
  rp.colorAttachmentCount = 1;
  rp.colorAttachments = &ca;
  const wgpu::RenderPassEncoder pass = cmd.BeginRenderPass(&rp);
  pass.SetPipeline(g_gpu.aoPipeline);
  pass.SetBindGroup(0, bg);
  pass.Draw(3);
  pass.End();
  s.ready = true;
}

// Render worker: the view multiplied by its occlusion (in the EFB pass).
void CompositeDraw(const aurora::gfx::DrawContext& ctx, const wgpu::RenderPassEncoder& pass, const void* payload, size_t,
                   void*) {
  DrawPayload d;
  std::memcpy(&d, payload, sizeof d);
  Slot& s = g_gpu.slots[d.slot % kSlots];
  if (s.ready && s.depth && !g_gpu.failed) {
    const wgpu::RenderPipeline pipe = CompositePipeline(ctx.device, ctx.layout);
    if (pipe) {
      std::array<wgpu::BindGroupEntry, 3> be{};
      be[0].binding = 0;
      be[0].textureView = wgpu::TextureView(s.depth);
      be[1].binding = 1;
      be[1].buffer = s.uniforms;
      be[1].size = sizeof(Params);
      be[2].binding = 2;
      be[2].textureView = s.aoView;
      wgpu::BindGroupDescriptor bgd{};
      bgd.layout = g_gpu.compLayout;
      bgd.entryCount = 3;
      bgd.entries = be.data();
      const wgpu::BindGroup bg = ctx.device.CreateBindGroup(&bgd);
      const auto& tgt = ctx.layout.colorAttachments[aurora::gfx::SceneColorAttachmentIndex];
      const float tw = static_cast<float>(tgt.width), th = static_cast<float>(tgt.height);
      // The depth snapshot has the target's size; the view rectangle is in its pixels.
      const float x0 = std::clamp(s.p.vp[0], 0.0f, tw), y0 = std::clamp(s.p.vp[1], 0.0f, th);
      const float x1 = std::clamp(s.p.vp[0] + s.p.vp[2], 0.0f, tw), y1 = std::clamp(s.p.vp[1] + s.p.vp[3], 0.0f, th);
      if (x1 > x0 && y1 > y0) {
        pass.SetPipeline(pipe);
        pass.SetBindGroup(0, bg);
        pass.SetViewport(0.0f, 0.0f, tw, th, 0.0f, 1.0f);
        pass.SetScissorRect(static_cast<uint32_t>(x0), static_cast<uint32_t>(y0), static_cast<uint32_t>(x1 - x0),
                            static_cast<uint32_t>(y1 - y0));
        pass.Draw(3);
      }
    }
  }
  if (s.depth) wgpuTextureViewRelease(s.depth);
  s.depth = nullptr;
  s.ready = false;
}

struct Quality {
  float scale;   // AO texels per view pixel
  int samples;
  float radius;  // world units (a floor tile is 1, a wall 3 high)
  float intensity;
};
Quality QualityOf(int level) {
  switch (level) {
  case 1: return {0.5f, 10, 0.3f, 0.9f};
  case 2: return {0.5f, 16, 0.35f, 1.1f};
  default: return {1.0f, 20, 0.4f, 1.25f};
  }
}

float EnvFloat(const char* name, float def) {
  const char* v = std::getenv(name);
  return v && *v ? static_cast<float>(std::atof(v)) : def;
}

}  // namespace

void ssao_note_projection() {
  if (graphics_settings().ssao <= 0) return;
  float p[7];
  GXGetProjectionv(p);
  if (p[0] != 0.0f) return;  // orthographic: 2D or a flat view
  std::memcpy(g_lastPersp.proj, p, sizeof p);
  GXGetViewportv(g_lastPersp.vp);
  g_lastPersp.valid = true;
}

void ssao_apply_view(float logicalW, float logicalH) {
  const int level = graphics_settings().ssao;
  if (level <= 0) {
    g_lastPersp.valid = false;
    return;
  }
  if (!g_lastPersp.valid || logicalW <= 0.0f || logicalH <= 0.0f || aurora::gfx::is_offscreen()) return;
  const ViewParams v = g_lastPersp;
  g_lastPersp.valid = false;  // the next view notes its own
  if (!g_task) {
    aurora::gfx::EncoderTaskDescriptor td;
    td.label = "simmy ssao";
    td.callback = &TaskEncode;
    g_task = aurora::gfx::register_encoder_task_type(td);
    if (!g_draw) {
      aurora::gfx::DrawTypeDescriptor dd;
      dd.label = "simmy ssao composite";
      dd.draw = &CompositeDraw;
      g_draw = aurora::gfx::register_draw_type(dd);
    }
  }
  if (!g_task || !g_draw) return;
  const uint32_t frame = aurora::gfx::current_frame();
  if (frame != g_frame) g_frame = frame, g_slotNext = 0;
  if (g_slotNext >= kSlots) return;

  aurora::gfx::ResolveDesc want;
  want.color = false;
  want.depth = true;
  aurora::gfx::ResolvedTargets out;
  if (!aurora::gfx::resolve_pass(want, out) || !out.depth || !out.width || !out.height) {
    if (!g_warned) std::fprintf(stderr, "[ssao] no depth snapshot on this device: ambient occlusion is off\n");
    g_warned = true;
    return;
  }

  const Quality q = QualityOf(level);
  TaskPayload t{};
  t.slot = static_cast<uint32_t>(g_slotNext);
  const float sx = static_cast<float>(out.width) / logicalW, sy = static_cast<float>(out.height) / logicalH;
  Params& p = t.p;
  p.vp[0] = std::floor(v.vp[0] * sx);
  p.vp[1] = std::floor(v.vp[1] * sy);
  p.vp[2] = std::max(1.0f, std::floor(v.vp[2] * sx));
  p.vp[3] = std::max(1.0f, std::floor(v.vp[3] * sy));
  p.vp[2] = std::min(p.vp[2], static_cast<float>(out.width) - p.vp[0]);
  p.vp[3] = std::min(p.vp[3], static_cast<float>(out.height) - p.vp[1]);
  if (p.vp[2] < 8.0f || p.vp[3] < 8.0f) return;
  p.proj[0] = v.proj[1], p.proj[1] = v.proj[2], p.proj[2] = v.proj[3], p.proj[3] = v.proj[4];
  // Stored depth (reversed Z): 1 - far + ndc * (far - near), ndc = A + B / z.
  const float zn = v.vp[4], zf = v.vp[5];
  p.depth[0] = v.proj[5], p.depth[1] = v.proj[6], p.depth[2] = 1.0f - zf, p.depth[3] = std::max(1e-6f, zf - zn);
  const float radius = EnvFloat("SIMMY_SSAO_RADIUS", q.radius);
  p.ao[0] = radius;
  p.ao[1] = EnvFloat("SIMMY_SSAO_INTENSITY", q.intensity);
  p.ao[2] = radius * 0.04f;
  p.ao[3] = v.proj[3] * p.vp[3] * 0.5f;  // m11 * height / 2: pixels per unit at distance 1
  t.aoW = std::max(1u, static_cast<uint32_t>(std::ceil(p.vp[2] * q.scale)));
  t.aoH = std::max(1u, static_cast<uint32_t>(std::ceil(p.vp[3] * q.scale)));
  p.size[0] = static_cast<float>(t.aoW), p.size[1] = static_cast<float>(t.aoH);
  p.size[2] = static_cast<float>(q.samples), p.size[3] = q.scale;
  p.misc[0] = EnvFloat("SIMMY_SSAO_DEBUG", 0.0f);
  if (std::fabs(p.proj[0]) < 1e-6f || std::fabs(p.proj[2]) < 1e-6f || std::fabs(p.depth[1]) < 1e-9f) return;

  t.depth = out.depth.Get();
  wgpuTextureViewAddRef(t.depth);
  if (!aurora::gfx::push_encoder_task(g_task, &t, sizeof t)) {
    wgpuTextureViewRelease(t.depth);
    return;
  }
  DrawPayload d{t.slot, 0};
  aurora::gfx::push_custom_draw(g_draw, &d, sizeof d);
  ++g_slotNext;
  static bool logged = false;
  if (!logged) {
    logged = true;
    std::fprintf(stderr, "[ssao] on (%s): view %gx%g of %ux%u, occlusion %ux%u, %d samples, radius %g\n",
                 level == 1 ? "low" : level == 2 ? "medium" : "high", static_cast<double>(p.vp[2]),
                 static_cast<double>(p.vp[3]), out.width, out.height, t.aoW, t.aoH, q.samples, static_cast<double>(radius));
  }
}

}  // namespace simmy
