// The FarcadeGL renderer (engine/gfx/renderer.h).
//
// How a frame is drawn:
//   - A purely offscreen context: fglCreateContext with window_id 0 and
//     page_flip 0 only creates a color and a depth surface (CREATE_SURFACE);
//     the screen is not touched until fglPresent, which is never called.
//     The frame is run with fglSubmit and copied out with fglReadPixels.
//   - Meshes are uploaded once per RenderMesh.key as buffers of
//     (position, normal) floats and reused; key 0 is uploaded for the frame
//     and freed after it.
//   - One lit shader per mix of directional / point / spot lights (FGSL
//     unrolls loops and the shader machine runs no branches, so the counts are
//     compiled in), at most kMaxLights lights per frame, cached.
//   - Unlit items use a flat shader, the sky one full-screen triangle at the
//     far plane drawn last (only the pixels no mesh covers are shaded; geometry
//     beyond about 1e6 * near is lost to the sky: depth 0.9999995).
//   - Post processing (exposure, tint, tonemap, contrast, saturation,
//     vignette, linear to sRGB) is the last part of each fragment shader:
//     the render targets are 8 bit, so a separate pass could not tonemap HDR.
//     Bloom is not implemented.
#include "gfx/renderer.h"
#include "gfx/shaders.h"
#include "gfx/feature_level.h"
#include "gfx/post_stack.h"
#include "gfx/gi.h"
#include "gfx/passes.h"
#include "gfx/shader_file.h"
#include "gfx/culling.h"
#include "stb/stb_image.h"

#if defined(FE_HOST)
#include "gfx/host/farcadegl_host.h"
#else
#include "farcadegl.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>

namespace fe::gfx {

uint32_t* builtin_texture(const char* path, uint32_t* w, uint32_t* h) {
    if (!path || strcmp(path, "builtin:checker") != 0) return nullptr;
    // 2 x 2 squares a repeat, light and mid grey, with a thin darker line along the square edges (it reads
    // the scale and slopes at a glance; the material colour tints it).
    const uint32_t n = 128;
    uint32_t* p = (uint32_t*)malloc(sizeof(uint32_t) * n * n);
    if (!p) return nullptr;
    for (uint32_t y = 0; y < n; y++)
        for (uint32_t x = 0; x < n; x++) {
            bool a = ((x / 64) ^ (y / 64)) & 1;
            uint32_t v = a ? 0xC8 : 0x96;
            uint32_t ex = x % 64, ey = y % 64;
            if (ex < 1 || ex > 62 || ey < 1 || ey > 62) v = v * 4 / 5;
            p[y * n + x] = 0xFF000000u | (v << 16) | (v << 8) | v;
        }
    *w = *h = n;
    return p;
}

namespace {

constexpr int kMaxLights = shaders::kMaxLights;
constexpr uint32_t kVertexBytes = 32;               // position xyz, normal xyz, UV
constexpr uint32_t kChunkVertices = 600000;         // a buffer holds up to 16 MiB; multiple of 3
constexpr int kMaxChunks = 8;
constexpr int kMaxCachedBuffers = 2048;             // the kernel allows 4096 per program
constexpr int kMaxTempBuffers = 1024;
constexpr int kMaxVariants = 20;                    // lit shaders kept (hooked ones too)
constexpr uint32_t kCommandBudget = 900 * 1024;     // submit before FGPU_MAX_COMMAND_BYTES (1 MiB)
constexpr uint32_t kUploadSlice = 8190;             // vertices converted per upload call (a multiple of 3)

struct MeshEntry {
    uint64_t key = 0;
    uint64_t last_frame = 0;
    uint32_t vertex_count = 0;
    uint32_t chunks = 0;
    FGLBuffer buffer[kMaxChunks] = {};
    uint32_t chunk_vertices[kMaxChunks] = {};
    bool used = false;
};

// Uniform locations of one shader (-1: the shader does not have it).
struct Locs {
    int post = -1, tint = -1, res = -1, mat = -1, cam = -1, sky = -1, gnd = -1;
    int l0 = -1, l1 = -1, l2 = -1, l3 = -1;
    int fwd = -1, rx = -1, ry = -1, zen = -1, hor = -1, grd = -1, sun = -1, suncol = -1, texture = -1;
    int lift = -1, gamma = -1, gain = -1, grain = -1;
    int gi = -1, gi0 = -1, gi1 = -1;
    int time = -1;                          // custom item shaders: u_time (seconds, delta, frame, 0)
    int cut = -1;                           // alpha cut-out threshold (u_cut.x)
    int detail = -1, det = -1;              // detail texture (u_detail) and its repeats / strength (u_det)
    int splat = -1, spl = -1, spt = -1, lay[4] = { -1, -1, -1, -1 };     // ground textures (DrawItem::splat_path)
};

struct Shader {
    FGLShader* sh = nullptr;
    Locs loc;
    shaders::PostKey key;                   // the post chain compiled in
    CloudKey clouds;                        // sky: the clouds compiled in
};

struct Variant {
    Shader shader;
    int nd = 0, np = 0, ns = 0;
    shaders::PostKey key;
    bool gi = false;
    uint64_t hook = 0;                      // ShaderSections::hook_id spliced in (0 = none)
    uint8_t mat = 0;                        // material features: 1 alpha cut-out, 2 two-sided, 4 detail texture
    bool unlit = false;                     // a hooked / material unlit shader (hook or mat only)
    uint64_t setup = 0;                     // the frame its frame uniforms were set for (+1)
    uint64_t last_use = 0;
    bool used = false;
};

// A .fshader's sections (shader_file.h), read once per path.
struct SectionsEntry {
    char path[256] = {};
    ShaderSections s;
    bool bad = false;                       // could not be read or parsed (warned once)
    uint64_t last_use = 0;
};

struct TextureEntry {
    char path[256] = {};
    FGLTexture texture = 0;
    uint64_t last_use = 0;
    bool missing = false;           // could not be read or decoded: `texture` is the shared white one
};

struct CustomShaderEntry {
    char path[256] = {};
    bool instanced = false;             // hook_instance spliced into its vertex shader
    Shader shader;
    uint64_t last_use = 0;
};

// The lights of a frame, packed for the lit shader.
struct LightSet {
    float l0[kMaxLights * 4];
    float l1[kMaxLights * 4];
    float l2[kMaxLights * 4];
    float l3[kMaxLights * 4];
    int nd = 0, np = 0, ns = 0;
    bool has_sun = false;
    Vec3 sun_dir;                           // towards the sun
    Vec3 sun_color;
    int nps = 0, nss = 0;                   // shadowed point / spot lights at the start of their groups
    const RenderLight* local[kMaxLocalShadows] = {};
};

struct Chosen {
    const RenderLight* light;
    float score;
};

float luma(const Vec3& c) { return 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z; }

double now_ms() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
}

FGLMat4 to_fgl(const Mat4& m) {
    FGLMat4 r;
    memcpy(r.m, m.m, sizeof(r.m));
    return r;
}

GraphicsFeatures make_features(const DeviceCaps& caps, const GraphicsSettings& settings) {
    GraphicsFeatures f;
    FeatureLevelChoice c = pick_feature_level(caps, settings.feature_level, settings.allow_gpu_effects_on_cpu);
    f.level = c.level;
    f.level_forced = c.forced;
    f.level_clamped = c.clamped;
    f.pass_caps = pass_caps(caps);
    f.gpu = caps.hw_3d;
    f.gpu_tier = c.level == FeatureLevel::GpuTier;
    f.shadows = f.gpu_tier && settings.shadows;
    f.ambient_occlusion = f.gpu_tier && settings.ambient_occlusion;
    f.bloom = f.gpu_tier && settings.bloom;
    f.antialiasing = f.gpu_tier && settings.antialiasing;
    f.pbr = f.gpu_tier && settings.pbr;
    f.local_shadows = f.gpu_tier && settings.local_shadows;
    f.gi = settings.gi_mode == GiMode::Probes;
    f.aa_mode = settings.aa_mode;
    f.ao_mode = settings.ao_mode;
    f.ssr = f.gpu_tier && settings.ssr;
    return f;
}

}  // namespace

struct Renderer::Impl {
    int width = 0, height = 0;              // the image
    int surf_w = 0, surf_h = 0;             // the surfaces: the image, or a band of it (render_rows)
    int band_y0 = 0;                        // the band being drawn: its first row in the image
    bool banding = false;
    FGLContext* gl = nullptr;
    Shader unlit[2], sky[2];                // [draft]
    Variant variants[kMaxVariants];
    FGLBuffer sky_buffer = 0;
    // Screen shaders (RenderScene::screen_shaders): their programs, the image as a texture, the readback.
    struct ScreenShader { char path[256] = {}; Shader shader; bool failed = false; uint64_t last_use = 0; };
    ScreenShader screen_progs[4];
    FGLTexture screen_tex = 0;
    int screen_tex_w = 0, screen_tex_h = 0;
    uint32_t* screen_buf = nullptr;         // XRGB: the image uploaded, then the pass read back
    size_t screen_cap = 0;
    double screen_time = 0;
    double item_time = 0;                   // u_time of custom item shaders (a wind sway): seconds rendered
    float item_dt = 0;
    uint32_t* pixels = nullptr;
    char error[200] = "";
    char warning[256] = "";             // take_warning()
    RendererStats stats;
    double init_ms = 0, init_shader_ms = 0; // init(): all, and the shader compiles in it
    bool in_render = false;
    uint64_t frame = 0;

    // Post stack (post_stack.h): the internal resolution, auto exposure, the
    // values of this frame's post chain.
    int rw = 0, rh = 0;                     // the surfaces being drawn (internal size; a band: the image)
    uint32_t* ipixels = nullptr;            // the internal-size readback, when it differs from the image
    size_t ipixels_cap = 0;
    AutoExposure ae;
    DynamicResolution dyn;
    PostFrame pf;
    double last_render_end_ms = 0;
    uint32_t post_frames = 0;

    // GPU tier (graphics_settings.h, passes.h)
    GraphicsSettings settings;
    bool hw = false;                        // FGPU_CAP_HW_3D: FarcadeGL runs on a graphics card
    DeviceCaps caps;                        // from fglGetDeviceInfo (feature_level.h)
    char backend[40] = "";
    GpuTier tier;
    // Culling (culling.h): the camera's items of the frame.
    struct VisList {
        int* idx = nullptr;
        DrawItem* items = nullptr;
        int cap = 0;
        ~VisList() { free(idx); free(items); }
    } vis;
    Culler culler;
    // Clouds (clouds.h): the noise textures (made the first time clouds are drawn), the wind clock, the
    // highest quality that compiled per layer count, and this frame's uniforms.
    FGLTexture cloud_noise = 0, cloud_weather = 0;
    float cloud_time = 0;
    uint8_t cloud_ok[4] = { 3, 3, 3, 3 };
    CloudFrame cloud_frame;
    bool make_cloud_textures() {
        if (cloud_noise && cloud_weather) return true;
        int w = 0, h = 0;
        uint32_t* px = clouds_noise_atlas(&w, &h);
        if (px && !cloud_noise) cloud_noise = fglCreateTexture(gl, (uint32_t)w, (uint32_t)h, px);
        free(px);
        px = clouds_weather_map(&w, &h);
        if (px && !cloud_weather) cloud_weather = fglCreateTexture(gl, (uint32_t)w, (uint32_t)h, px);
        free(px);
        return cloud_noise && cloud_weather;
    }
    // Probe GI (gi.h): updated once a frame on the CPU, uploaded as a texture both tiers sample.
    GiSystem gi;
    FGLTexture gi_tex = 0;
    uint64_t gi_uploaded = 0;
    uint32_t* gi_pixels = nullptr;
    bool gi_started = false;
    struct GiFrame { bool on = false; float u0[4] = {}, u1[4] = {}; } gi_frame;
    bool tier_ran = false;                  // the last frame used the GPU tier

    // Particles (particles.h): drawn over the read-back image.
    ParticleRaster particle_raster;
    Occluder* occluders = nullptr;
    int occluder_cap = 0;
    void draw_particles(const RenderScene& scene, uint32_t* dst, int y0, int rows, bool rgba) {
        if ((!scene.particles || scene.particle_batch_count <= 0) && (!scene.labels || scene.label_count <= 0)) return;
        int n = scene.particles_depth_test ? scene.item_count : 0;
        if (occluder_cap < n) {
            Occluder* nb = (Occluder*)realloc(occluders, sizeof(Occluder) * (n < 64 ? 64 : n * 2));
            if (nb) { occluders = nb; occluder_cap = n < 64 ? 64 : n * 2; }
        }
        int m = 0;
        for (int i = 0; i < n && occluders && m < occluder_cap; i++) {
            const DrawItem& it = scene.items[i];
            if (it.foliage) continue;                       // grass does not hide particles
            occluders[m].positions = it.mesh.positions;
            occluders[m].vertex_count = it.mesh.draw_count ? it.mesh.draw_count : it.mesh.vertex_count;
            occluders[m].model = it.model;
            m++;
        }
        particle_raster.draw(scene.particles, scene.particle_batch_count, scene.labels, scene.label_count, scene.camera.view, scene.camera.proj, occluders, m,
                             dst, width, height, y0, rows, rgba, scene.read_asset, scene.asset_user);
    }

    // Mesh cache: open addressing on key, entries never move between rebuilds.
    MeshEntry* table = nullptr;
    uint32_t table_cap = 0, table_used = 0;
    int cached_buffers = 0;
    bool out_of_buffers = false;            // the last upload failed for want of GPU memory
    FGLBuffer temp[kMaxTempBuffers];
    int temp_count = 0;
    float* scratch = nullptr;               // kUploadSlice interleaved vertices
    FGLTexture white_texture = 0;
    FGLTexture zero_tex = 0;                // all channels 0 (no ground layer weights)
    TextureEntry textures[128];
    CustomShaderEntry custom_shaders[32];
    SectionsEntry sections[32];
    uint64_t bad_hooks[16] = {};            // hook sets whose base tier shader did not compile (drawn without them)
    int bad_hook_next = 0;
    bool hook_is_bad(uint64_t id) const { for (uint64_t b : bad_hooks) if (b == id) return true; return false; }

    void set_error(const char* what, int code = 0) {
        if (code) snprintf(error, sizeof error, "%s (error %d)", what, code);
        else snprintf(error, sizeof error, "%s", what);
    }

    // ---- context

    bool make_context(int w, int h) {
        FGLContextDesc d;
        memset(&d, 0, sizeof d);
        surf_w = w;
        surf_h = h;
        d.width = (uint32_t)w;
        d.height = (uint32_t)h;
        d.window_id = 0;                    // never presented: offscreen
        d.depth = 1;
        d.page_flip = 0;
        gl = fglCreateContext(&d);
        if (!gl) { set_error("FarcadeGL: cannot create the render surfaces"); return false; }
        // FGSL's attribute locations by name: position 0, normal 1, color 2 (not used), texcoord 3.
        static const FGLAttribute attrs[4] = { { 0, 3 }, { 12, 3 }, { 0, 0 }, { 24, 2 } };
        fglVertexLayout(gl, kVertexBytes, 4, attrs);
        return true;
    }

    // Surfaces of w x h (buffers and shaders belong to the device, not to the
    // context: only the surfaces are recreated).
    bool ensure_surface(int w, int h) {
        if (gl && surf_w == w && surf_h == h) return true;
        if (gl) fglDestroyContext(gl);
        gl = nullptr;
        return make_context(w, h);
    }

    // A band is drawn through a viewport as big as the image, shifted up by
    // the band's first row: the rasterizer clips to the (smaller) surface.
    void emit_viewport() {
        if (pass_vp[2] > 0) fglViewport(gl, pass_vp[0], pass_vp[1], pass_vp[2], pass_vp[3]);
        else if (banding) fglViewport(gl, 0, -band_y0, width, height);
    }
    int pass_vp[4] = {};                    // a GPU tier pass's viewport (an atlas tile), 0 = none

    // ---- shaders

    static void find_locs(FGLShader* sh, Locs* l) {
        l->post = fglUniformLocation(sh, "u_post");
        l->tint = fglUniformLocation(sh, "u_tint");
        l->res = fglUniformLocation(sh, "u_res");
        l->mat = fglUniformLocation(sh, "u_mat");
        l->cam = fglUniformLocation(sh, "u_cam");
        l->sky = fglUniformLocation(sh, "u_sky");
        l->gnd = fglUniformLocation(sh, "u_gnd");
        l->l0 = fglUniformLocation(sh, "u_l0");
        l->l1 = fglUniformLocation(sh, "u_l1");
        l->l2 = fglUniformLocation(sh, "u_l2");
        l->l3 = fglUniformLocation(sh, "u_l3");
        l->fwd = fglUniformLocation(sh, "u_fwd");
        l->rx = fglUniformLocation(sh, "u_rx");
        l->ry = fglUniformLocation(sh, "u_ry");
        l->zen = fglUniformLocation(sh, "u_zen");
        l->hor = fglUniformLocation(sh, "u_hor");
        l->grd = fglUniformLocation(sh, "u_grd");
        l->sun = fglUniformLocation(sh, "u_sun");
        l->suncol = fglUniformLocation(sh, "u_suncol");
        l->texture = fglUniformLocation(sh, "u_texture");
        l->lift = fglUniformLocation(sh, "u_lift");
        l->gamma = fglUniformLocation(sh, "u_gamma");
        l->gain = fglUniformLocation(sh, "u_gain");
        l->grain = fglUniformLocation(sh, "u_grain");
        l->gi = fglUniformLocation(sh, "u_gi");
        l->gi0 = fglUniformLocation(sh, "u_gi0");
        l->gi1 = fglUniformLocation(sh, "u_gi1");
        l->time = fglUniformLocation(sh, "u_time");
        l->cut = fglUniformLocation(sh, "u_cut");
        l->detail = fglUniformLocation(sh, "u_detail");
        l->det = fglUniformLocation(sh, "u_det");
        l->splat = fglUniformLocation(sh, "u_splat");
        l->spl = fglUniformLocation(sh, "u_spl");
        l->spt = fglUniformLocation(sh, "u_spt");
        for (int i = 0; i < 4; i++) {
            char nm[16];
            snprintf(nm, sizeof nm, "u_lay%d", i);
            l->lay[i] = fglUniformLocation(sh, nm);
        }
    }

    CompileGate gate;

    bool compile(Shader* out, const char* vs, const char* fs, const char* what) {
        double t0 = now_ms();
        if (!gate.may_compile(t0)) { set_error("compiling shaders"); return false; }
        FGLShader* sh = fglCreateShader(gl, vs, fs);
        if (sh) gate.compiled();
        stats.shader_ms += now_ms() - t0;
        stats.shaders_compiled++;
        if (!in_render) init_shader_ms += now_ms() - t0;
        if (!sh) {
            snprintf(error, sizeof error, "%s shader: %s", what, fglShaderLog(gl));
            return false;
        }
        out->sh = sh;
        find_locs(sh, &out->loc);
        return true;
    }

    // A texture that cannot be read or decoded is not fatal: it is drawn
    // plain white (the object's color still shows), remembered so it is not
    // retried every frame, and reported once through take_warning().
    FGLTexture missing_texture(const char* path, const char* why) {
        snprintf(warning, sizeof warning, "texture %s: %s (drawn without it)", path, why);
        TextureEntry* slot = nullptr;
        for (TextureEntry& e : textures) if (!e.texture) { slot = &e; break; }
        if (!slot) {
            slot = &textures[0];
            for (TextureEntry& e : textures) if (e.last_use < slot->last_use) slot = &e;
            if (!slot->missing) fglDestroyTexture(gl, slot->texture);
        }
        snprintf(slot->path, sizeof slot->path, "%s", path);
        slot->texture = white_texture;
        slot->missing = true;
        slot->last_use = frame;
        return white_texture;
    }

    FGLTexture texture_for(const char* path, const RenderScene& scene) {
        for (TextureEntry& e : textures) {
            if (e.texture && strcmp(e.path, path) == 0) { e.last_use = frame; return e.texture; }
        }
        uint32_t bw = 0, bh = 0;
        if (uint32_t* bp = builtin_texture(path, &bw, &bh)) {
            FGLTexture texture = fglCreateTexture(gl, bw, bh, bp);
            free(bp);
            if (!texture) { snprintf(error, sizeof error, "FarcadeGL: cannot upload texture %s", path); return 0; }
            return keep_texture(path, texture);
        }
        if (!scene.read_asset) { set_error("FarcadeGL: no asset reader for texture"); return 0; }
        size_t size = 0;
        uint8_t* bytes = (uint8_t*)scene.read_asset(path, &size, scene.asset_user);
        if (!bytes) return missing_texture(path, "cannot be read");
        if (size == 0 || size > 128u * 1024u * 1024u || size > 0x7FFFFFFFu) {
            free(bytes);
            return missing_texture(path, "has an invalid size");
        }
        int w = 0, h = 0, comp = 0;
        if (!stbi_info_from_memory(bytes, (int)size, &w, &h, &comp) || w < 1 || h < 1 || w > 4096 || h > 4096) {
            free(bytes);
            return missing_texture(path, "is not an image this renderer reads (or larger than 4096)");
        }
        stbi_uc* rgba = stbi_load_from_memory(bytes, (int)size, &w, &h, &comp, 4);
        free(bytes);
        if (!rgba) return missing_texture(path, "cannot be decoded");
        uint32_t* pixels = (uint32_t*)malloc((size_t)w * (size_t)h * sizeof(uint32_t));
        if (!pixels) { stbi_image_free(rgba); set_error("out of memory decoding texture"); return 0; }
        for (size_t i = 0, n = (size_t)w * h; i < n; i++)
            pixels[i] = ((uint32_t)rgba[i * 4 + 3] << 24) | ((uint32_t)rgba[i * 4] << 16) | ((uint32_t)rgba[i * 4 + 1] << 8) | rgba[i * 4 + 2];
        stbi_image_free(rgba);
        FGLTexture texture = fglCreateTexture(gl, (uint32_t)w, (uint32_t)h, pixels);
        free(pixels);
        if (!texture) { snprintf(error, sizeof error, "FarcadeGL: cannot upload texture %s", path); return 0; }
        return keep_texture(path, texture);
    }

    // Puts a texture into the cache (dropping the least recently used one when full).
    FGLTexture keep_texture(const char* path, FGLTexture texture) {
        TextureEntry* slot = nullptr;
        for (TextureEntry& e : textures) if (!e.texture) { slot = &e; break; }
        if (!slot) {
            slot = &textures[0];
            for (TextureEntry& e : textures) if (e.last_use < slot->last_use) slot = &e;
            if (!slot->missing) fglDestroyTexture(gl, slot->texture);
        }
        snprintf(slot->path, sizeof slot->path, "%s", path);
        slot->texture = texture;
        slot->missing = false;
        slot->last_use = frame;
        return texture;
    }

    // The sections of a .fshader (hooks and / or a full shader), cached by path; null when the file cannot be
    // read or parsed (a warning says why, once).
    const ShaderSections* sections_for(const char* path, const RenderScene& scene) {
        for (SectionsEntry& e : sections)
            if (e.path[0] && strcmp(e.path, path) == 0) { e.last_use = frame; return e.bad ? nullptr : &e.s; }
        SectionsEntry* slot = &sections[0];
        for (SectionsEntry& e : sections) { if (!e.path[0]) { slot = &e; break; } if (e.last_use < slot->last_use) slot = &e; }
        free_shader_sections(&slot->s);
        *slot = SectionsEntry();
        snprintf(slot->path, sizeof slot->path, "%s", path);
        slot->last_use = frame;
        size_t size = 0;
        char* source = scene.read_asset ? (char*)scene.read_asset(path, &size, scene.asset_user) : nullptr;
        char perr[128] = {};
        if (!source) snprintf(perr, sizeof perr, "cannot read it");
        else if (!parse_shader_sections(source, size, &slot->s, perr, sizeof perr)) {}
        free(source);
        if (perr[0]) {
            slot->bad = true;
            snprintf(warning, sizeof warning, "shader %s: %s", path, perr);
            return nullptr;
        }
        return &slot->s;
    }

    static const ShaderSections* tier_sections(void* user, const char* path, const RenderScene& scene) {
        return static_cast<Impl*>(user)->sections_for(path, scene);
    }
    static void tier_splat(void* user, FGLShader* sh, int splat, const int* lay, int spl, const DrawItem& it, const RenderScene& scene) {
        static_cast<Impl*>(user)->bind_splat(sh, splat, lay, spl, it, scene);
    }
    static FGLTexture tier_texture(void* user, const char* path, const RenderScene& scene) {
        Impl* I = static_cast<Impl*>(user);
        FGLTexture t = path && path[0] ? I->texture_for(path, scene) : 0;
        return t ? t : I->white_texture;
    }

    Shader* custom_shader(const char* path, const RenderScene& scene, bool instanced = false) {
        for (CustomShaderEntry& e : custom_shaders)
            if (e.shader.sh && e.instanced == instanced && strcmp(e.path, path) == 0) { e.last_use = frame; return &e.shader; }
        if (!scene.read_asset) { set_error("FarcadeGL: no asset reader for shader"); return nullptr; }
        size_t size = 0;
        char* source = (char*)scene.read_asset(path, &size, scene.asset_user);
        if (!source) { snprintf(error, sizeof error, "FarcadeGL: cannot read shader %s", path); return nullptr; }
        if (size > shaders::kSourceBytes * 2) {
            free(source);
            snprintf(error, sizeof error, "FarcadeGL: shader file is too large (%s)", path);
            return nullptr;
        }
        char* vs = (char*)malloc(shaders::kSourceBytes);
        char* fs = (char*)malloc(shaders::kSourceBytes);
        if (!vs || !fs) {
            free(source); free(vs); free(fs);
            set_error("out of memory loading shader");
            return nullptr;
        }
        char parse_error[96];
        bool parsed = parse_shader_file(source, size, vs, shaders::kSourceBytes, fs, shaders::kSourceBytes,
                                        parse_error, sizeof parse_error);
        free(source);
        if (!parsed) {
            snprintf(error, sizeof error, "FarcadeGL: %s (%s)", path, parse_error);
            free(vs); free(fs);
            return nullptr;
        }
        if (instanced && !hook_instance(vs, shaders::kSourceBytes)) {
            snprintf(error, sizeof error, "FarcadeGL: %s: instancing does not fit in the vertex shader", path);
            free(vs); free(fs);
            return nullptr;
        }
        Shader shader;
        bool ok = compile(&shader, vs, fs, path);
        free(vs); free(fs);
        if (!ok) return nullptr;
        CustomShaderEntry* slot = nullptr;
        for (CustomShaderEntry& e : custom_shaders) if (!e.shader.sh) { slot = &e; break; }
        if (!slot) {
            slot = &custom_shaders[0];
            for (CustomShaderEntry& e : custom_shaders) if (e.last_use < slot->last_use) slot = &e;
            drop(&slot->shader);
        }
        snprintf(slot->path, sizeof slot->path, "%s", path);
        slot->instanced = instanced;
        slot->shader = shader;
        slot->last_use = frame;
        return &slot->shader;
    }

    // ---- screen shaders

    Shader* screen_shader(const char* path, const RenderScene& scene) {
        for (ScreenShader& e : screen_progs)
            if (e.path[0] && strcmp(e.path, path) == 0) { e.last_use = frame; return e.failed ? nullptr : &e.shader; }
        ScreenShader* slot = &screen_progs[0];
        for (ScreenShader& e : screen_progs) {
            if (!e.path[0]) { slot = &e; break; }
            if (e.last_use < slot->last_use) slot = &e;
        }
        if (slot->path[0]) { drop(&slot->shader); *slot = ScreenShader(); }
        if (!gate.may_compile(now_ms())) return nullptr;            // next frame (compile budget)
        snprintf(slot->path, sizeof slot->path, "%s", path);
        slot->last_use = frame;
        slot->failed = true;                                        // until it compiled
        if (!scene.read_asset) return nullptr;
        size_t size = 0;
        char* source = (char*)scene.read_asset(path, &size, scene.asset_user);
        if (!source) { snprintf(warning, sizeof warning, "screen shader %s: cannot read it", path); return nullptr; }
        // The fragment part alone gets the standard vertex part: a full screen triangle with `uv`.
        static const char kVertex[] =
            "// @vertex\n"
            "attribute vec3 position;\n"
            "varying vec2 uv;\n"
            "void main() {\n"
            "    uv = vec2(position.x * 0.5 + 0.5, 0.5 - position.y * 0.5);\n"
            "    gl_Position = vec4(position.xy, 0.0, 1.0);\n"
            "}\n";
        bool has_vertex = strstr(source, "@vertex") != nullptr;
        bool has_fragment = strstr(source, "@fragment") != nullptr;
        size_t cap = size + sizeof kVertex + 32;
        char* full = (char*)malloc(cap);
        char* vs = (char*)malloc(shaders::kSourceBytes);
        char* fs = (char*)malloc(shaders::kSourceBytes);
        bool ok = full && vs && fs && size < shaders::kSourceBytes;
        if (ok) {
            size_t n = 0;
            if (!has_vertex) { memcpy(full, kVertex, sizeof kVertex - 1); n = sizeof kVertex - 1; }
            if (!has_vertex && !has_fragment) { memcpy(full + n, "// @fragment\n", 13); n += 13; }
            memcpy(full + n, source, size);
            n += size;
            char perr[96];
            ok = parse_shader_file(full, n, vs, shaders::kSourceBytes, fs, shaders::kSourceBytes, perr, sizeof perr);
            if (!ok) snprintf(warning, sizeof warning, "screen shader %s: %s", path, perr);
        } else {
            snprintf(warning, sizeof warning, "screen shader %s: too large", path);
        }
        free(source);
        free(full);
        if (ok) {
            char keep[sizeof error];
            snprintf(keep, sizeof keep, "%s", error);
            ok = compile(&slot->shader, vs, fs, path);
            if (!ok) {
                snprintf(warning, sizeof warning, "screen shader %s", error);
                snprintf(error, sizeof error, "%s", keep);
            }
        }
        free(vs);
        free(fs);
        slot->failed = !ok;
        return ok ? &slot->shader : nullptr;
    }

    // Runs the screen shaders over `pixels` (the finished RGBA image): each pass draws a full screen
    // triangle into the context's surface (rw x rh) reading the image as a texture, and is read back.
    // A shader that cannot be read or compiled is skipped (take_warning tells once).
    void apply_screen_shaders(const RenderScene& scene, float dt) {
        screen_time += dt;
        size_t img = (size_t)width * (size_t)height, rb = (size_t)rw * (size_t)rh;
        size_t need = img > rb ? img : rb;
        if (screen_cap < need) {
            free(screen_buf);
            screen_buf = (uint32_t*)malloc(need * 4);
            screen_cap = screen_buf ? need : 0;
            if (!screen_buf) return;
        }
        for (int i = 0; i < scene.screen_shader_count && i < 4; i++) {
            const char* path = scene.screen_shaders[i];
            if (!path || !path[0]) continue;
            Shader* sh = screen_shader(path, scene);
            if (!sh || !sh->sh) continue;
            // The image so far, as XRGB, into the texture.
            for (size_t k = 0; k < img; k++) {
                uint32_t p = pixels[k];
                screen_buf[k] = ((p & 0xFFu) << 16) | (p & 0xFF00u) | ((p >> 16) & 0xFFu);
            }
            if (!screen_tex || screen_tex_w != width || screen_tex_h != height) {
                if (screen_tex) fglDestroyTexture(gl, screen_tex);
                screen_tex = fglCreateTexture(gl, (uint32_t)width, (uint32_t)height, screen_buf);
                screen_tex_w = width;
                screen_tex_h = height;
                if (!screen_tex) { screen_tex_w = screen_tex_h = 0; set_warning_once("screen shaders: cannot create the image texture"); return; }
            } else if (fglTextureData(gl, screen_tex, screen_buf, (uint32_t)width * 4) != 0) {
                set_warning_once("screen shaders: cannot upload the image");
                return;
            }
            FGLShader* p = sh->sh;
            fglClearColor(gl, 0, 0, 0);
            fglClear(gl, FGL_COLOR_BUFFER_BIT | FGL_DEPTH_BUFFER_BIT);
            fglDisable(gl, FGL_DEPTH_TEST | FGL_CULL_FACE);
            fglUseShader(gl, p);
            fglUniform4f(p, fglUniformLocation(p, "u_res"), (float)width, (float)height, 1.0f / (float)width, 1.0f / (float)height);
            fglUniform4f(p, fglUniformLocation(p, "u_time"), (float)screen_time, dt, (float)frame, 0.0f);
            fglUniform4f(p, fglUniformLocation(p, "u_params"), scene.screen_params[0], scene.screen_params[1], scene.screen_params[2], scene.screen_params[3]);
            fglUniformTexture(gl, p, fglUniformLocation(p, "u_screen"), screen_tex, FGL_TEXTURE_LINEAR | FGL_TEXTURE_CLAMP);
            fglSetModel(gl, to_fgl(Mat4::identity()));
            fglDraw(gl, sky_buffer, 0, 3);
            if (submit() != 0 || fglReadPixels(gl, screen_buf, (uint32_t)rw * 4) != 0) {
                set_warning_once("screen shaders: the pass failed");
                return;
            }
            upscale_xrgb_to_rgba(screen_buf, rw, rh, pixels, width, height);
            stats.screen_passes++;
        }
    }
    void set_warning_once(const char* w) {
        if (!warning[0]) snprintf(warning, sizeof warning, "%s", w);
    }

    void drop(Shader* s) {
        if (s->sh) fglDestroyShader(gl, s->sh);
        *s = Shader();
    }

    // The unlit and the sky shader (compiled on first use, cached).
    bool use_shader(Shader* s, bool sky_shader, const shaders::PostKey& key, CloudKey ck = CloudKey()) {
        if (s->sh && s->key == key && s->clouds == ck) return true;
        if (s->sh) drop(s);
        char* vs = (char*)malloc(shaders::kSourceBytes);
        char* fs = (char*)malloc(shaders::kSourceBytes);
        if (!vs || !fs) { free(vs); free(fs); set_error("out of memory"); return false; }
        if (sky_shader) { shaders::sky_vertex(vs, shaders::kSourceBytes); shaders::sky_fragment(fs, shaders::kSourceBytes, key, ck); }
        else { shaders::unlit_vertex(vs, shaders::kSourceBytes); shaders::unlit_fragment(fs, shaders::kSourceBytes, key); }
        bool ok = compile(s, vs, fs, sky_shader ? "sky" : "unlit");
        if (ok) { s->key = key; s->clouds = ck; }
        free(vs);
        free(fs);
        return ok;
    }

    bool make_shaders() {
        const uint32_t white = 0xFFFFFFFFu;                 // opaque (alpha cut-out reads the top byte)
        white_texture = fglCreateTexture(gl, 1, 1, &white);
        if (!white_texture) { set_error("FarcadeGL: cannot create the default texture"); return false; }
        // The sky: one triangle that covers the screen.
        static const float tri[24] = {
            -1, -1, 0, 0, 0, 0, 0, 0,
             3, -1, 0, 0, 0, 0, 1, 0,
            -1,  3, 0, 0, 0, 0, 0, 1
        };
        sky_buffer = fglCreateBuffer(gl, sizeof tri);
        if (!sky_buffer || fglBufferData(gl, sky_buffer, 0, tri, sizeof tri) != 0) {
            set_error("FarcadeGL: cannot create the sky buffer");
            return false;
        }
        return true;
    }

    // The lit shader for this mix of lights (compiled once, least recently
    // used ones are dropped).
    Variant* lit_slot(int nd, int np, int ns, const shaders::PostKey& key, bool gi, const ShaderSections* hk, bool unlit_v, uint8_t mat = 0) {
        uint64_t hook = hk ? hk->hook_id : 0;
        if (!hook && !mat) unlit_v = false;
        for (Variant& v : variants) {
            if (v.used && v.hook == hook && v.mat == mat && v.unlit == unlit_v && v.key == key &&
                (unlit_v || (v.nd == nd && v.np == np && v.ns == ns && v.gi == gi))) { v.last_use = frame; return &v; }
        }
        Variant* slot = nullptr;
        for (Variant& v : variants) if (!v.used) { slot = &v; break; }
        if (!slot) {
            slot = &variants[0];
            for (Variant& v : variants) if (v.last_use < slot->last_use) slot = &v;
            drop(&slot->shader);
            slot->used = false;
        }
        char* vs = (char*)malloc(shaders::kSourceBytes);
        char* fs = (char*)malloc(shaders::kSourceBytes);
        if (!vs || !fs) { free(vs); free(fs); set_error("out of memory"); return nullptr; }
        if (unlit_v) {
            shaders::unlit_vertex(vs, shaders::kSourceBytes);
            shaders::unlit_fragment(fs, shaders::kSourceBytes, key);
        } else {
            shaders::lit_vertex(vs, shaders::kSourceBytes);
            shaders::lit_fragment(fs, shaders::kSourceBytes, nd, np, ns, key, gi);
        }
        // The hooks (shader_file.h): the base shaders already sample u_texture.
        if ((hk || mat) && (!hook_vertex(vs, shaders::kSourceBytes, hk ? hk->displace : nullptr, true) ||
                            !hook_fragment(fs, shaders::kSourceBytes, hk ? hk->surface : nullptr, false, (mat & 4) != 0, (mat & 16) != 0) ||
                            !hook_material(fs, shaders::kSourceBytes, (mat & 1) != 0, (mat & 2) != 0) ||
                            ((mat & 8) && !hook_instance(vs, shaders::kSourceBytes)))) {
            free(vs); free(fs);
            set_error("FarcadeGL: a shader hook does not fit in the shader source");
            return nullptr;
        }
        Shader s;
        bool ok = compile(&s, vs, fs, unlit_v ? "unlit (hooked)" : (hk ? "lit (hooked)" : "lit"));
        free(vs);
        free(fs);
        if (!ok) return nullptr;
        slot->shader = s;
        slot->nd = nd; slot->np = np; slot->ns = ns; slot->key = key; slot->gi = gi;
        slot->hook = hook; slot->mat = mat; slot->unlit = unlit_v; slot->setup = 0;
        slot->used = true;
        slot->last_use = frame;
        return slot;
    }

    Shader* lit_variant(int nd, int np, int ns, const shaders::PostKey& key, bool gi) {
        Variant* v = lit_slot(nd, np, ns, key, gi, nullptr, false);
        return v ? &v->shader : nullptr;
    }

    // ---- mesh cache

    static uint32_t hash_key(uint64_t k) {
        k ^= k >> 33; k *= 0xff51afd7ed558ccdull; k ^= k >> 33; k *= 0xc4ceb9fe1a85ec53ull; k ^= k >> 33;
        return (uint32_t)k;
    }

    MeshEntry* find_entry(uint64_t key) {
        if (!table_cap) return nullptr;
        for (uint32_t i = hash_key(key) & (table_cap - 1);; i = (i + 1) & (table_cap - 1)) {
            MeshEntry& e = table[i];
            if (!e.used) return nullptr;
            if (e.key == key) return &e;
        }
    }

    void free_entry_buffers(MeshEntry& e) {
        for (uint32_t c = 0; c < e.chunks; c++) {
            if (e.buffer[c]) { fglDestroyBuffer(gl, e.buffer[c]); cached_buffers--; }
            e.buffer[c] = 0;
        }
        e.chunks = 0;
    }

    // Rebuilds the table with the entries accepted by keep (and grows it).
    bool rebuild(uint32_t want_cap, bool only_current_frame) {
        uint32_t cap = 64;
        while (cap < want_cap) cap *= 2;
        MeshEntry* nt = (MeshEntry*)calloc(cap, sizeof(MeshEntry));
        if (!nt) { set_error("out of memory"); return false; }
        uint32_t used = 0;
        for (uint32_t i = 0; i < table_cap; i++) {
            MeshEntry& e = table[i];
            if (!e.used) continue;
            if (only_current_frame && e.last_frame != frame) { free_entry_buffers(e); continue; }
            uint32_t j = hash_key(e.key) & (cap - 1);
            while (nt[j].used) j = (j + 1) & (cap - 1);
            nt[j] = e;
            used++;
        }
        free(table);
        table = nt;
        table_cap = cap;
        table_used = used;
        return true;
    }

    MeshEntry* insert_entry(uint64_t key) {
        if ((table_used + 1) * 2 > table_cap && !rebuild(table_cap * 2, false)) return nullptr;
        uint32_t i = hash_key(key) & (table_cap - 1);
        while (table[i].used) i = (i + 1) & (table_cap - 1);
        table[i] = MeshEntry();
        table[i].used = true;
        table[i].key = key;
        table_used++;
        return &table[i];
    }

    void forget_all() {
        for (uint32_t i = 0; i < table_cap; i++) if (table[i].used) free_entry_buffers(table[i]);
        free(table);
        table = nullptr;
        table_cap = table_used = 0;
        cached_buffers = 0;
    }

    // Creates the buffers of a mesh and fills them (position and normal
    // interleaved; a missing normal is the face normal).
    bool upload(const RenderMesh& m, uint32_t vc, FGLBuffer* bufs, uint32_t* counts, uint32_t* nchunks) {
        uint32_t chunks = (vc + kChunkVertices - 1) / kChunkVertices;
        if (chunks > (uint32_t)kMaxChunks) { set_error("mesh too large"); return false; }
        *nchunks = 0;
        for (uint32_t c = 0; c < chunks; c++) {
            uint32_t first = c * kChunkVertices;
            uint32_t n = vc - first < kChunkVertices ? vc - first : kChunkVertices;
            FGLBuffer b = fglCreateBuffer(gl, n * kVertexBytes);
            if (!b) { out_of_buffers = true; return false; }       // GPU memory full: the caller drops the mesh
            bufs[c] = b;
            counts[c] = n;
            (*nchunks)++;
            for (uint32_t s = 0; s < n; s += kUploadSlice) {
                uint32_t k = n - s < kUploadSlice ? n - s : kUploadSlice;
                for (uint32_t v = 0; v < k; v += 3) {
                    uint32_t at = first + s + v;
                    Vec3 p0 = m.positions[at], p1 = m.positions[at + 1], p2 = m.positions[at + 2];
                    Vec3 n0, n1, n2;
                    if (m.normals) {
                        n0 = m.normals[at]; n1 = m.normals[at + 1]; n2 = m.normals[at + 2];
                    } else {
                        n0 = n1 = n2 = normalize(cross(p1 - p0, p2 - p0));
                    }
                    const Vec3 ps[3] = { p0, p1, p2 };
                    const Vec3 ns[3] = { n0, n1, n2 };
                    for (int t = 0; t < 3; t++) {
                        float* o = scratch + (v + t) * 8;
                        o[0] = ps[t].x; o[1] = ps[t].y; o[2] = ps[t].z;
                        o[3] = ns[t].x; o[4] = ns[t].y; o[5] = ns[t].z;
                        if (m.uvs) {
                            o[6] = m.uvs[(size_t)(at + t) * 2]; o[7] = m.uvs[(size_t)(at + t) * 2 + 1];
                        } else if (fabsf(ns[t].y) > fabsf(ns[t].x) && fabsf(ns[t].y) > fabsf(ns[t].z)) {
                            o[6] = ps[t].x + 0.5f; o[7] = ps[t].z + 0.5f;
                        } else if (fabsf(ns[t].x) > fabsf(ns[t].z)) {
                            o[6] = ps[t].z + 0.5f; o[7] = ps[t].y + 0.5f;
                        } else {
                            o[6] = ps[t].x + 0.5f; o[7] = ps[t].y + 0.5f;
                        }
                    }
                }
                double tu = now_ms();
                int ur = fglBufferData(gl, b, s * kVertexBytes, scratch, k * kVertexBytes);
                stats.upload_ms += now_ms() - tu;
                if (ur != 0) {
                    set_error("FarcadeGL: cannot upload a vertex buffer");
                    return false;
                }
            }
        }
        return true;
    }

    // The buffers of a mesh for this frame (nullptr and error set on failure).
    // Copies of an instanced mesh in one buffer (one draw places up to this many instances).
    static uint32_t instance_copies(uint32_t vc) {
        uint32_t k = vc ? 131072u / vc : 1u;
        return k < 1 ? 1 : (k > 128 ? 128 : k);
    }

    // The buffer of an instanced mesh: `copies` copies one after another, each vertex's normal scaled by
    // 1 + its copy number (hook_instance reads it back), cached by the mesh's key.
    MeshEntry* instanced_buffers(const RenderMesh& m, MeshEntry* temp_entry) {
        uint32_t vc = m.vertex_count / 3 * 3;
        uint32_t k = instance_copies(vc);
        RenderMesh r;
        r.key = m.key ? (m.key ^ (0x9E3779B97F4A7C15ull * (uint64_t)(k + 1))) | 1ull : 0;
        r.vertex_count = vc * k;
        if (r.key) {
            MeshEntry* e = find_entry(r.key);
            if (e && e->vertex_count == r.vertex_count) { e->last_frame = frame; return e; }
        }
        size_t n = (size_t)r.vertex_count;
        Vec3* pos = (Vec3*)malloc(sizeof(Vec3) * n);
        Vec3* nrm = (Vec3*)malloc(sizeof(Vec3) * n);
        float* uv = m.uvs ? (float*)malloc(sizeof(float) * 2 * n) : nullptr;
        if (!pos || !nrm || (m.uvs && !uv)) { free(pos); free(nrm); free(uv); set_error("out of memory"); return nullptr; }
        for (uint32_t v = 0; v < vc; v += 3) {
            Vec3 fn = normalize(cross(m.positions[v + 1] - m.positions[v], m.positions[v + 2] - m.positions[v]));
            for (int t = 0; t < 3; t++) {
                Vec3 nn = m.normals ? m.normals[v + t] : fn;
                float l = length(nn);
                nrm[v + t] = l > 1e-6f ? nn * (1.0f / l) : Vec3(0, 1, 0);
            }
        }
        for (uint32_t c = 0; c < k; c++) {
            size_t at = (size_t)c * vc;
            memcpy(pos + at, m.positions, sizeof(Vec3) * vc);
            for (uint32_t v = 0; v < vc; v++) nrm[at + v] = nrm[v] * (1.0f + (float)c);
            if (uv) memcpy(uv + at * 2, m.uvs, sizeof(float) * 2 * vc);
        }
        r.positions = pos;
        r.normals = nrm;
        r.uvs = uv;
        MeshEntry* e = mesh_buffers(r, temp_entry);
        free(pos);
        free(nrm);
        free(uv);
        return e;
    }

    // The storage buffer of an instanced mesh's instances (0: none; the error is set on a real failure).
    FGLBuffer instance_buffer(const RenderMesh& m) {
        uint32_t bytes = m.instance_count * 48u;
        if (!bytes || bytes > FGPU_MAX_BUFFER_BYTES) return 0;
        uint64_t key = m.instance_key ? (m.instance_key ^ 0x1A57A11CEull) | 1ull : 0;
        MeshEntry* e = key ? find_entry(key) : nullptr;
        if (e && e->vertex_count == m.instance_count && e->chunks == 1) { e->last_frame = frame; return e->buffer[0]; }
        if (key && cached_buffers + 1 > kMaxCachedBuffers) {
            if (!rebuild(table_cap, true)) return 0;
            if (cached_buffers + 1 > kMaxCachedBuffers) { stats.meshes_dropped++; return 0; }
        }
        if (!key && temp_count + 1 > kMaxTempBuffers) { set_error("too many uncached meshes in one frame"); return 0; }
        FGLBuffer b = fglCreateBuffer(gl, bytes);
        if (!b) { stats.meshes_dropped++; return 0; }
        double tu = now_ms();
        int ur = fglBufferData(gl, b, 0, m.instances, bytes);
        stats.upload_ms += now_ms() - tu;
        if (ur != 0) { fglDestroyBuffer(gl, b); set_error("FarcadeGL: cannot upload an instance buffer"); return 0; }
        stats.uploads++;
        if (!key) { temp[temp_count++] = b; return b; }
        e = find_entry(key);
        if (e) free_entry_buffers(*e);
        else if (!(e = insert_entry(key))) { fglDestroyBuffer(gl, b); return 0; }
        e->vertex_count = m.instance_count;
        e->chunks = 1;
        e->buffer[0] = b;
        e->chunk_vertices[0] = 0;
        e->last_frame = frame;
        cached_buffers += 1;
        return b;
    }

    MeshEntry* mesh_buffers(const RenderMesh& m, MeshEntry* temp_entry) {
        uint32_t vc = m.vertex_count / 3 * 3;
        if (!m.positions || !vc) return nullptr;
        if (m.instances) return instanced_buffers(m, temp_entry);
        if (m.key == 0) {
            if (temp_count + kMaxChunks > kMaxTempBuffers) { set_error("too many uncached meshes in one frame"); return nullptr; }
            *temp_entry = MeshEntry();
            out_of_buffers = false;
            if (!upload(m, vc, temp_entry->buffer, temp_entry->chunk_vertices, &temp_entry->chunks)) {
                for (uint32_t c = 0; c < temp_entry->chunks; c++) fglDestroyBuffer(gl, temp_entry->buffer[c]);
                if (out_of_buffers) { out_of_buffers = false; stats.meshes_dropped++; }
                return nullptr;
            }
            for (uint32_t c = 0; c < temp_entry->chunks; c++) temp[temp_count++] = temp_entry->buffer[c];
            temp_entry->vertex_count = vc;
            stats.uploads++;
            return temp_entry;
        }
        MeshEntry* e = find_entry(m.key);
        if (e && e->vertex_count == vc) { e->last_frame = frame; return e; }
        if (e) free_entry_buffers(*e);                  // same key, other data: upload again
        uint32_t need = (vc + kChunkVertices - 1) / kChunkVertices;
        if (cached_buffers + (int)need > kMaxCachedBuffers) {
            // Drop what this frame has not used.
            if (!rebuild(table_cap, true)) return nullptr;
            e = find_entry(m.key);
            // Still full: this mesh is left out of the frame (counted), the rest still draws. A big world
            // then loses its last items rather than the whole frame going back to the CPU preview.
            if (cached_buffers + (int)need > kMaxCachedBuffers) { stats.meshes_dropped++; return nullptr; }
        }
        if (!e) {
            e = insert_entry(m.key);
            if (!e) return nullptr;
        }
        FGLBuffer bufs[kMaxChunks];
        uint32_t counts[kMaxChunks], chunks = 0;
        out_of_buffers = false;
        e->last_frame = frame;                          // kept by a rebuild below
        bool ok = upload(m, vc, bufs, counts, &chunks);
        if (!ok && out_of_buffers) {
            // GPU memory is full: free the meshes this frame has not used and try once more.
            for (uint32_t c = 0; c < chunks; c++) fglDestroyBuffer(gl, bufs[c]);
            chunks = 0;
            if (rebuild(table_cap, true) && (e = find_entry(m.key)) != nullptr) {
                out_of_buffers = false;
                ok = upload(m, vc, bufs, counts, &chunks);
            }
        }
        if (!ok) {
            for (uint32_t c = 0; c < chunks; c++) fglDestroyBuffer(gl, bufs[c]);
            if (e) { e->vertex_count = 0; e->chunks = 0; }
            // Still no room: the mesh is left out of this frame (counted), the rest draws.
            if (out_of_buffers) { out_of_buffers = false; stats.meshes_dropped++; }
            return nullptr;
        }
        e->vertex_count = vc;
        e->chunks = chunks;
        e->last_frame = frame;
        for (uint32_t c = 0; c < chunks; c++) { e->buffer[c] = bufs[c]; e->chunk_vertices[c] = counts[c]; }
        cached_buffers += (int)chunks;
        stats.uploads++;
        return e;
    }

    void free_temps() {
        for (int i = 0; i < temp_count; i++) fglDestroyBuffer(gl, temp[i]);
        temp_count = 0;
    }

    // ---- lights

    static void put4(float* a, int i, float x, float y, float z, float w) {
        a[i * 4 + 0] = x; a[i * 4 + 1] = y; a[i * 4 + 2] = z; a[i * 4 + 3] = w;
    }

    // Picks up to kMaxLights lights, strongest first (directional lights
    // before the others, nearer and brighter point and spot lights first) and
    // packs them directional, point, spot.
    // max_local > 0: up to that many point / spot lights with Shadows on get
    // an atlas shadow (best score first, while the atlas has tiles: a spot
    // takes 1, a point 6); they go first in their group.
    static void pack_lights(const RenderScene& s, LightSet* out, int max_local = 0) {
        Chosen pick[kMaxLights];
        int n = 0;
        float sun_score = 0;
        for (int i = 0; i < s.light_count; i++) {
            const RenderLight& l = s.lights[i];
            float power = l.intensity * luma(l.color);
            if (!(power > 0.0f)) continue;
            float score;
            if (l.type == LightType::Directional) {
                score = 1.0e6f + power;
                if (power > sun_score) {
                    sun_score = power;
                    out->has_sun = true;
                    out->sun_dir = normalize(-l.direction);
                    out->sun_color = l.color * l.intensity;
                }
            } else {
                Vec3 d = l.position - s.camera.position;
                score = power / (1.0f + dot(d, d));
            }
            // keep the best kMaxLights
            if (n < kMaxLights) {
                pick[n++] = { &l, score };
            } else {
                int worst = 0;
                for (int k = 1; k < n; k++) if (pick[k].score < pick[worst].score) worst = k;
                if (score > pick[worst].score) pick[worst] = { &l, score };
            }
        }
        out->nd = out->np = out->ns = 0;
        out->nps = out->nss = 0;
        bool shadowed[kMaxLights] = {};
        if (max_local > 0) {
            if (max_local > kMaxLocalShadows) max_local = kMaxLocalShadows;
            int tiles = kAtlasTiles * kAtlasTiles, count = 0;
            for (;;) {
                int best = -1;
                for (int k = 0; k < n; k++) {
                    const RenderLight& l = *pick[k].light;
                    if (shadowed[k] || !l.shadows || l.type == LightType::Directional) continue;
                    if ((l.type == LightType::Point ? 6 : 1) > tiles) continue;
                    if (best < 0 || pick[k].score > pick[best].score) best = k;
                }
                if (best < 0 || count == max_local) break;
                shadowed[best] = true;
                tiles -= pick[best].light->type == LightType::Point ? 6 : 1;
                count++;
            }
        }
        // Group by type: directional, point, spot; within a group the
        // shadowed lights first.
        int idx = 0;
        for (int pass = 0; pass < 5; pass++) {
            // 0 directional, 1 shadowed points, 2 points, 3 shadowed spots, 4 spots
            int type = pass == 0 ? 0 : (pass <= 2 ? 1 : 2);
            bool want_shadow = pass == 1 || pass == 3;
            LightType want = type == 0 ? LightType::Directional : (type == 1 ? LightType::Point : LightType::Spot);
            for (int k = 0; k < n; k++) {
                const RenderLight& l = *pick[k].light;
                if (l.type != want) continue;
                if (type != 0 && shadowed[k] != want_shadow) continue;
                if (want_shadow) {
                    out->local[out->nps + out->nss] = &l;
                    if (type == 1) out->nps++; else out->nss++;
                }
                Vec3 dir = length(l.direction) > 0.0f ? normalize(l.direction) : Vec3(0, -1, 0);
                Vec3 col = l.color * l.intensity;
                float range = l.range > 0.001f ? l.range : 0.001f;
                put4(out->l0, idx, l.position.x, l.position.y, l.position.z, range);
                // The spot cone is in l3 and, for the GPU tier's shaders (short of
                // uniform space), also in the w of l1 / l2 (the base tier reads xyz only).
                float outer_c = fcos(radians(fclamp(l.spot_angle * 0.5f, 0.5f, 89.0f)));
                float inner_c = fcos(radians(fclamp(l.spot_angle * 0.5f, 0.5f, 89.0f)) * (1.0f - fclamp(l.spot_blend, 0.0f, 1.0f)));
                if (inner_c < outer_c + 1e-4f) inner_c = outer_c + 1e-4f;
                put4(out->l1, idx, dir.x, dir.y, dir.z, outer_c);
                put4(out->l2, idx, col.x, col.y, col.z, inner_c);
                float outer = radians(fclamp(l.spot_angle * 0.5f, 0.5f, 89.0f));
                float blend = fclamp(l.spot_blend, 0.0f, 1.0f);
                float c_outer = fcos(outer);
                float c_inner = fcos(outer * (1.0f - blend));
                if (c_inner < c_outer + 1e-4f) c_inner = c_outer + 1e-4f;
                put4(out->l3, idx, c_outer, c_inner, 0, 0);
                idx++;
                if (type == 0) out->nd++;
                else if (type == 1) out->np++;
                else out->ns++;
            }
        }
    }

    // ---- uniforms

    void set_post(const Shader& s, const PostProcess& p) {
        const Locs& l = s.loc;
        fglUniform4f(s.sh, l.post, pf.exposure_ev, p.contrast, p.saturation, fclamp(p.vignette, 0.0f, 1.0f));
        fglUniform4f(s.sh, l.tint, p.tint.x, p.tint.y, p.tint.z, (float)(int)p.tonemap);
        fglUniform4f(s.sh, l.res, (float)rw, (float)rh, 0, banding ? (float)band_y0 : 0.0f);
        if (l.lift >= 0) {
            fglUniform4f(s.sh, l.lift, pf.lift[0], pf.lift[1], pf.lift[2], 0);
            fglUniform4f(s.sh, l.gamma, pf.inv_gamma[0], pf.inv_gamma[1], pf.inv_gamma[2], 0);
            fglUniform4f(s.sh, l.gain, pf.gain[0], pf.gain[1], pf.gain[2], 0);
        }
        if (l.grain >= 0) fglUniform4f(s.sh, l.grain, pf.grain[0], pf.grain[1], pf.grain[2], 0);
    }

    void set_lit_frame(const Shader& s, const RenderScene& scene, const LightSet& ls) {
        const Locs& l = s.loc;
        set_post(s, scene.post);
        const Vec3& c = scene.camera.position;
        fglUniform4f(s.sh, l.cam, c.x, c.y, c.z, 0);
        const SkyLight& sl = scene.sky_light;
        fglUniform4f(s.sh, l.sky, sl.sky_color.x * sl.intensity, sl.sky_color.y * sl.intensity, sl.sky_color.z * sl.intensity, 0);
        fglUniform4f(s.sh, l.gnd, sl.ground_color.x * sl.intensity, sl.ground_color.y * sl.intensity, sl.ground_color.z * sl.intensity, 0);
        if (gi_frame.on && l.gi >= 0) {
            fglUniform4f(s.sh, l.gi0, gi_frame.u0[0], gi_frame.u0[1], gi_frame.u0[2], gi_frame.u0[3]);
            fglUniform4f(s.sh, l.gi1, gi_frame.u1[0], gi_frame.u1[1], gi_frame.u1[2], gi_frame.u1[3]);
            fglUniformTexture(gl, s.sh, l.gi, gi_tex, FGL_TEXTURE_LINEAR | FGL_TEXTURE_CLAMP);
        }
        uint32_t total = (uint32_t)(ls.nd + ls.np + ls.ns);
        if (total) {
            fglUniformArray(s.sh, l.l0, 0, ls.l0, total);
            fglUniformArray(s.sh, l.l1, 0, ls.l1, total);
            fglUniformArray(s.sh, l.l2, 0, ls.l2, total);
            fglUniformArray(s.sh, l.l3, 0, ls.l3, total);
        }
    }

    void set_sky_frame(Shader& sky, const RenderScene& scene, const LightSet& ls) {
        const Locs& l = sky.loc;
        const Sky& k = scene.sky;
        set_post(sky, scene.post);
        // The camera basis from the view matrix (its rows) and the projection.
        const Mat4& v = scene.camera.view;
        Vec3 right(v.m[0], v.m[4], v.m[8]), up(v.m[1], v.m[5], v.m[9]), back(v.m[2], v.m[6], v.m[10]);
        bool ortho = scene.camera.proj.m[15] == 1.0f && scene.camera.proj.m[11] == 0.0f;
        float px = scene.camera.proj.m[0], py = scene.camera.proj.m[5];
        Vec3 rx = ortho || px == 0 ? Vec3(0, 0, 0) : right * (1.0f / px);
        Vec3 ry = ortho || py == 0 ? Vec3(0, 0, 0) : up * (1.0f / py);
        fglUniform4f(sky.sh, l.fwd, -back.x, -back.y, -back.z, 0);
        fglUniform4f(sky.sh, l.rx, rx.x, rx.y, rx.z, 0);
        fglUniform4f(sky.sh, l.ry, ry.x, ry.y, ry.z, 0);
        float i = k.intensity;
        bool flat = k.mode == SkyMode::Color;
        fglUniform4f(sky.sh, l.zen, k.zenith.x * i, k.zenith.y * i, k.zenith.z * i, flat ? 1.0f : 0.0f);
        fglUniform4f(sky.sh, l.hor, k.horizon.x * i, k.horizon.y * i, k.horizon.z * i, 0);
        fglUniform4f(sky.sh, l.grd, k.ground.x * i, k.ground.y * i, k.ground.z * i, 0);
        if (ls.has_sun && k.sun_size > 0.0f && !flat) {
            float r = radians(fclamp(k.sun_size, 0.05f, 60.0f) * 0.5f);
            fglUniform4f(sky.sh, l.sun, ls.sun_dir.x, ls.sun_dir.y, ls.sun_dir.z, fcos(r));
            Vec3 c = ls.sun_color * 4.0f;
            fglUniform4f(sky.sh, l.suncol, c.x, c.y, c.z, 0);
        } else {
            fglUniform4f(sky.sh, l.sun, 0, 1, 0, 2.0f);         // cos > 1: no disc
            fglUniform4f(sky.sh, l.suncol, 0, 0, 0, 0);
        }
    }

    // ---- frame

    int submit() {
        double t = now_ms();
        int r = fglSubmit(gl);
        stats.submit_ms += now_ms() - t;
        return r;
    }

    // Binds the mesh of `it` and draws it with the shader and uniforms set by the caller.
    bool draw_mesh(const DrawItem& it, bool count, bool* failed) {
        MeshEntry temp_entry;
        // Instanced: the instances' buffer first (it may rebuild the cache table), then the mesh's copies.
        FGLBuffer inst = 0;
        if (it.mesh.instances) {
            inst = instance_buffer(it.mesh);
            if (!inst) { *failed = error[0] != 0; return false; }
        }
        MeshEntry* e = mesh_buffers(it.mesh, &temp_entry);
        if (!e) {
            // An item without vertices is skipped; a real failure has set the error.
            *failed = error[0] != 0;
            return false;
        }
        // Keep the command buffer under the kernel's size limit.
        if ((gl->cmd_len + 4096u) * 4u > kCommandBudget) {
            if (submit() != 0) {
                set_error("FarcadeGL: submit failed", gl->error);
                *failed = true;
                return false;
            }
            emit_viewport();                // the next buffer binds the target again, which resets it
        }
        // A mirroring model matrix (negative determinant) turns the triangles
        // inside out: draw both faces, the depth test keeps the right ones.
        const float* m = it.model.m;
        Vec3 c0(m[0], m[1], m[2]), c1(m[4], m[5], m[6]), c2(m[8], m[9], m[10]);
        if (it.double_sided || dot(c0, cross(c1, c2)) < 0.0f) fglDisable(gl, FGL_CULL_FACE);
        else fglEnable(gl, FGL_CULL_FACE);
        fglSetModel(gl, to_fgl(it.model));
        if (inst) {
            // A draw per `copies` instances, u_inst.x = the first. A program without instancing draws nothing.
            int loc = gl->shader ? fglUniformLocation(gl->shader, "u_inst") : -1;
            uint32_t vc = it.mesh.vertex_count / 3 * 3;
            uint32_t copies = vc ? e->vertex_count / vc : 0;
            uint32_t n = it.mesh.draw_count ? it.mesh.draw_count / vc : it.mesh.instance_count;
            if (n > it.mesh.instance_count) n = it.mesh.instance_count;
            if (loc < 0 || !copies || e->chunks < 1) return true;
            fglBindStorageBuffer(gl, 1, inst);
            for (uint32_t base = 0; base < n; base += copies) {
                uint32_t k = n - base < copies ? n - base : copies;
                fglUniform4f(gl->shader, loc, (float)base, 0.0f, 0.0f, 0.0f);
                fglDraw(gl, e->buffer[0], 0, k * vc);
                if (count) stats.draws++;
            }
            if (count) stats.triangles += (int)(n * vc / 3);
            return true;
        }
        uint32_t first = 0;
        uint32_t limit = it.mesh.draw_count ? it.mesh.draw_count / 3 * 3 : e->vertex_count;
        for (uint32_t c = 0; c < e->chunks && first < limit; c++) {
            uint32_t k = e->chunk_vertices[c];
            if (k > limit - first) k = limit - first;
            if (k) fglDraw(gl, e->buffer[c], 0, k);
            first += k;
        }
        if (count) {
            stats.draws++;
            stats.triangles += (int)(first / 3);
        }
        return true;
    }

    bool draw_item(const DrawItem& it, const Shader& s, const RenderScene& scene, bool* failed) {
        FGLTexture texture = it.texture_path && it.texture_path[0] ? texture_for(it.texture_path, scene) : white_texture;
        if (!texture) { *failed = true; return false; }
        fglUseShader(gl, s.sh);
        fglUniform4f(s.sh, s.loc.mat, it.color.x, it.color.y, it.color.z, it.roughness);
        fglUniformTexture(gl, s.sh, s.loc.texture, texture, FGL_TEXTURE_LINEAR);
        if (s.loc.time >= 0) fglUniform4f(s.sh, s.loc.time, (float)item_time, item_dt, (float)frame, 0.0f);
        if (s.loc.cut >= 0) fglUniform4f(s.sh, s.loc.cut, it.alpha_cut, 0.0f, 0.0f, 0.0f);
        if (s.loc.detail >= 0) {
            FGLTexture dt = it.detail_path && it.detail_path[0] ? texture_for(it.detail_path, scene) : white_texture;
            fglUniformTexture(gl, s.sh, s.loc.detail, dt ? dt : white_texture, FGL_TEXTURE_LINEAR);
            fglUniform4f(s.sh, s.loc.det, it.detail_repeats, it.detail_strength, 0.0f, 0.0f);
        }
        if (s.loc.splat >= 0) bind_splat(s.sh, s.loc.splat, s.loc.lay, s.loc.spl, it, scene);
        if (s.loc.spt >= 0) fglUniform4f(s.sh, s.loc.spt, it.splat_tint, 0.0f, 0.0f, 0.0f);
        return draw_mesh(it, true, failed);
    }

    FGLTexture zero_texture() {
        if (!zero_tex) {
            uint32_t z = 0;
            zero_tex = fglCreateTexture(gl, 1, 1, &z);
        }
        return zero_tex ? zero_tex : white_texture;
    }

    // The ground textures of an item (DrawItem::splat_path) into a program's samplers and u_spl.
    void bind_splat(FGLShader* sh, int splat, const int* lay, int spl, const DrawItem& it, const RenderScene& scene) {
        FGLTexture w = it.splat_path && it.splat_path[0] ? texture_for(it.splat_path, scene) : 0;
        fglUniformTexture(gl, sh, splat, w ? w : zero_texture(), FGL_TEXTURE_LINEAR | FGL_TEXTURE_CLAMP);
        for (int i = 0; i < 4; i++) {
            if (lay[i] < 0) continue;
            const char* p = it.splat_layers[i];
            FGLTexture t = p && p[0] ? texture_for(p, scene) : 0;
            fglUniformTexture(gl, sh, lay[i], t ? t : white_texture, FGL_TEXTURE_LINEAR);
        }
        if (spl >= 0) fglUniform4f(sh, spl, it.splat_uv[0], it.splat_uv[1], it.splat_layer_repeats, it.splat_distance);
    }

    // ---- GPU tier hook: the passes draw their meshes through this
    static bool tier_draw_mesh(void* user, const DrawItem& it, bool count, bool* failed) {
        return static_cast<Impl*>(user)->draw_mesh(it, count, failed);
    }
    static void tier_set_viewport(void* user, int x, int y, int w, int h) {
        Impl* I = static_cast<Impl*>(user);
        I->pass_vp[0] = x; I->pass_vp[1] = y; I->pass_vp[2] = w; I->pass_vp[3] = h;
        if (w > 0) fglViewport(I->gl, x, y, w, h);
    }

    // The one place where caps + settings become what runs (feature_level.h).
    GraphicsFeatures feature_set() const { return make_features(caps, settings); }

    bool update_gi(const RenderScene& scene, float dt) {
        double t0 = now_ms();
        GiInput in;
        in.items = scene.shadow_items ? scene.shadow_items : scene.items;
        in.item_count = scene.shadow_items ? scene.shadow_item_count : scene.item_count;
        in.lights = scene.lights;
        in.light_count = scene.light_count;
        const SkyLight& sl = scene.sky_light;
        in.sky_color = sl.sky_color * sl.intensity;
        in.ground_color = sl.ground_color * sl.intensity;
        in.camera = scene.camera.position;
        in.dt = dt;
        GiParams gp;
        gp.density = settings.gi_density;
        gp.update = settings.gi_update;
        gp.bounce = scene.sky_light.gi_bounce;
        gp.intensity = scene.sky_light.gi_intensity;
        gi.update(in, gp, !gi_started);
        gi_started = true;
        if (!gi_pixels) gi_pixels = (uint32_t*)malloc((size_t)GiSystem::kTexW * GiSystem::kTexH * 4);
        if (!gi_pixels) { set_error("out of memory"); return false; }
        if (!gi_tex || gi_uploaded != gi.version()) {
            gi.encode(gi_pixels);
            if (!gi_tex) gi_tex = fglCreateTexture(gl, GiSystem::kTexW, GiSystem::kTexH, gi_pixels);
            else if (fglTextureData(gl, gi_tex, gi_pixels, GiSystem::kTexW * 4) != 0) { set_error("FarcadeGL: cannot upload the GI probes"); return false; }
            if (!gi_tex) { set_error("FarcadeGL: cannot create the GI texture"); return false; }
            gi_uploaded = gi.version();
        }
        gi.uniforms(gi_frame.u0, gi_frame.u1);
        gi_frame.on = true;
        stats.gi_ms = now_ms() - t0;
        return true;
    }

    // rows == 0: the whole image into `pixels` (as RGBA); else rows
    // [y0, y0 + rows) into dst (XRGB, width * rows words). Bands are not
    // available while the GPU tier or fog is on (render_rows fails then).
    // The camera passes draw `out->items`: the items of `in` the camera can see. Shadows and GI keep
    // every item (out->shadow_items).
    void cull(const RenderScene& in, RenderScene* out) {
        *out = in;
        out->shadow_items = in.items;
        out->shadow_item_count = in.item_count;
        stats.items_in = in.item_count;
        if (in.item_count <= 0) return;
        if (vis.cap < in.item_count) {
            int nc = in.item_count * 2;
            int* ni = (int*)realloc(vis.idx, sizeof(int) * (size_t)nc);
            if (ni) vis.idx = ni;
            DrawItem* nit = (DrawItem*)realloc((void*)vis.items, sizeof(DrawItem) * (size_t)nc);
            if (nit) vis.items = nit;
            if (!ni || !nit) return;
            vis.cap = nc;
        }
        CullStats cs;
        int n = culler.run(in, settings.occlusion_culling, vis.idx, &cs);
        for (int i = 0; i < n; i++) vis.items[i] = in.items[vis.idx[i]];
        out->items = vis.items;
        out->item_count = n;
        stats.culled_frustum = cs.frustum_culled;
        stats.culled_occlusion = cs.occlusion_culled;
        stats.occluders = cs.occluders;
        stats.occluder_triangles = cs.occluder_triangles;
        stats.cull_ms = cs.ms;
    }

    bool render(const RenderScene& scene_in, int y0 = 0, int rows = 0, uint32_t* dst = nullptr) {
        double t0 = now_ms();
        stats = RendererStats();
        in_render = true;
        error[0] = 0;
        banding = rows > 0;
        band_y0 = y0;
        RenderScene scene;
        cull(scene_in, &scene);

        // Internal resolution (post_stack.h): the passes draw at iw x ih and the image is upscaled
        // when read back. Bands are always drawn at full size (the editor has its own adaptive resolution).
        float scale = 1.0f;
        if (!banding) {
            scale = fclamp(settings.render_scale, 0.25f, 1.0f);
            if (settings.dynamic_resolution) {
                float lo = fclamp(settings.min_render_scale, 0.25f, scale);
                if (dyn.scale > scale || dyn.scale < lo) dyn.scale = fclamp(dyn.scale, lo, scale);
                scale = dyn.scale;
            } else {
                dyn.scale = scale;
            }
        }
        int iw = DynamicResolution::internal_size(width, scale);
        int ih = DynamicResolution::internal_size(height, scale);
        // Supersampling: more pixels than the image, averaged down when read back (never in bands, never
        // above 4096 a side).
        if (!banding && settings.ssaa != SSAAMode::Off && !scene.draft) {
            float ss = (settings.ssaa == SSAAMode::X4 ? 2.0f : 1.41421356f) * scale;
            float lim = 4096.0f / (float)(width > height ? width : height);
            if (ss > lim) ss = lim;
            if (ss > 1.01f) {
                iw = (int)((float)width * ss + 0.5f);
                ih = (int)((float)height * ss + 0.5f);
            }
        }
        // TAA drives the upscale: the passes before its resolve draw at the internal size and the resolve writes the
        // full size image (so there is no CPU upscale). Only when the GPU tier will really run.
        bool taa_up = false;
        if (!banding && (iw < width || ih < height) && settings.antialiasing && settings.aa_mode == AAMode::TAA && !scene.draft) {
            GpuPlan tp = GpuTier::plan(scene, feature_set());
            taa_up = tp.any() && tp.aa;
        }
        rw = banding || taa_up ? width : iw;
        rh = banding || taa_up ? height : ih;
        stats.render_scale = (float)iw / (float)width;
        stats.taa_upscale = taa_up;
        stats.internal_width = taa_up ? iw : rw;
        stats.internal_height = banding ? rows : (taa_up ? ih : rh);
        if (!ensure_surface(rw, banding ? rows : rh)) return false;
        gl->error = 0;
        frame++;

        // This frame's post chain values: the exposure is the manual one plus the automatic one (measured
        // from the previous frame). Bands of one image share the values of the image.
        float dt = scene.delta_time;
        if (dt < 0) dt = last_render_end_ms > 0 ? fclamp((float)((t0 - last_render_end_ms) * 0.001), 0.0f, 0.25f) : 1.0f / 60.0f;
        if (!banding) { post_frames++; item_time += dt; item_dt = dt; }
        pf = PostFrame::make(scene.post, scene.post.auto_exposure ? ae.ev : 0.0f, post_frames, scene.draft, false);
        stats.exposure_ev = pf.exposure_ev;

        // Probe GI: update on the CPU, upload when the probes changed (not for bands, not for draft frames)
        gi_frame.on = false;
        if (settings.gi_mode == GiMode::Probes && !scene.draft && !banding) {
            if (!update_gi(scene, dt)) return false;
        } else if (settings.gi_mode == GiMode::Probes && !scene.draft && gi_tex && gi_started) {
            gi_frame.on = true;                     // bands of one image use the probes of that image
            gi.uniforms(gi_frame.u0, gi_frame.u1);
        }

        // The GPU tier replaces the main pass below (passes.cpp); the readback is shared.
        GpuPlan plan = GpuTier::plan(scene, feature_set());
        LightSet ls;
        pack_lights(scene, &ls, plan.local_shadows ? settings.local_shadow_lights : 0);
        // Clouds: the quality is the object's, capped by the settings (and Low for draft frames).
        {
            CloudKey ck;
            if (scene.clouds_on && settings.clouds != CloudSetting::Off) {
                int layers = scene.clouds.layers < 1 ? 1 : (scene.clouds.layers > 3 ? 3 : scene.clouds.layers);
                int q = (int)scene.clouds.quality + 1, cap = (int)settings.clouds;
                if (q > cap) q = cap;
                if (scene.draft && q > 1) q = 1;
                if (q > cloud_ok[layers]) q = cloud_ok[layers];
                if (q > 0 && make_cloud_textures()) { ck.quality = (uint8_t)q; ck.layers = (uint8_t)layers; }
            }
            if (ck.quality) {
                if (!banding) cloud_time += dt;
                const SkyLight& sl = scene.sky_light;
                Vec3 sun_col = ls.has_sun ? ls.sun_color : Vec3(0, 0, 0);
                clouds_frame(scene.clouds, ck, scene.camera.position, cloud_time, ls.has_sun ? ls.sun_dir : Vec3(0, 1, 0), sun_col,
                             sl.sky_color * sl.intensity, (uint32_t)frame, &cloud_frame);
            } else {
                cloud_frame = CloudFrame();
            }
        }
        // Textures and custom shaders run in the GPU tier too: hooks (shader_file.h) in every pass, a full
        // custom shader for its own object in the lit pass.
        bool run_tier = plan.any();
        if (run_tier && banding) {
            set_error("FarcadeGL: bands are not available with the GPU tier or fog");
            in_render = false;
            return false;
        }
        bool failed = false;
        bool tier_done = false;
        tier_ran = run_tier;
        if (tier_ran) {
            PackedLights pl;
            pl.l0 = ls.l0; pl.l1 = ls.l1; pl.l2 = ls.l2; pl.l3 = ls.l3;
            pl.nd = ls.nd; pl.np = ls.np; pl.ns = ls.ns;
            pl.has_sun = ls.has_sun; pl.sun_dir = ls.sun_dir; pl.sun_color = ls.sun_color;
            pl.nps = ls.nps; pl.nss = ls.nss;
            for (int i = 0; i < ls.nps + ls.nss; i++) pl.local[i] = ls.local[i];
            PassHost host;
            host.user = this;
            host.draw_mesh = &Impl::tier_draw_mesh;
            host.set_viewport = &Impl::tier_set_viewport;
            if (taa_up) { host.iw = iw; host.ih = ih; }
            host.gi_on = gi_frame.on;
            host.gi_texture = gi_tex;
            memcpy(host.gi0, gi_frame.u0, sizeof host.gi0);
            memcpy(host.gi1, gi_frame.u1, sizeof host.gi1);
            host.clouds = cloud_frame;
            host.cloud_noise = cloud_noise;
            host.cloud_weather = cloud_weather;
            host.cloud_ok = cloud_ok;
            host.sections = &Impl::tier_sections;
            host.texture = &Impl::tier_texture;
            host.splat = &Impl::tier_splat;
            host.time[0] = (float)item_time; host.time[1] = item_dt; host.time[2] = (float)frame;
            host.warn = [](void* u, const char* text) {
                Impl* I = static_cast<Impl*>(u);
                if (!I->warning[0]) snprintf(I->warning, sizeof I->warning, "%s", text);
            };
            failed = !tier.render(gl, scene, pl, settings, plan, host, pf, error, (int)sizeof error);
            stats.cloud_quality = tier.cloud_quality();
            if (failed && !error[0]) set_error("FarcadeGL: the GPU tier failed");
            tier_done = true;
        }
        if (!tier_done) {
        bool any_lit = false;
        for (int i = 0; i < scene.item_count; i++) if (!scene.items[i].unlit) { any_lit = true; break; }
        Shader* lit = nullptr;
        if (any_lit) {
            lit = lit_variant(ls.nd, ls.np, ls.ns, pf.key, gi_frame.on);
            if (!lit) return false;
            set_lit_frame(*lit, scene, ls);
        }
        Shader& unlit_s = unlit[scene.draft ? 1 : 0];
        Shader& sky_s = sky[scene.draft ? 1 : 0];
        bool any_unlit = false;
        for (int i = 0; i < scene.item_count; i++) if (scene.items[i].unlit) { any_unlit = true; break; }
        if (any_unlit && !use_shader(&unlit_s, false, pf.key)) return false;
        // The sky with the clouds; a cloud variant that does not compile steps down a quality.
        {
            CloudKey ck = cloud_frame.key;
            while (!use_shader(&sky_s, true, pf.key, ck)) {
                if (!ck.quality || gate.deferred) return false;
                cloud_ok[ck.layers] = (uint8_t)(ck.quality - 1);
                ck.quality--;
                error[0] = 0;
            }
            cloud_frame.key = ck;
            stats.cloud_quality = ck.quality;
        }
        if (any_unlit) set_post(unlit_s, scene.post);
        set_sky_frame(sky_s, scene, ls);

        fglClearColor(gl, 0, 0, 0);
        fglClear(gl, FGL_COLOR_BUFFER_BIT | FGL_DEPTH_BUFFER_BIT);
        emit_viewport();
        fglSetProjection(gl, to_fgl(scene.camera.proj));
        fglSetView(gl, to_fgl(scene.camera.view));
        fglEnable(gl, FGL_DEPTH_TEST | FGL_CULL_FACE);

        for (int i = 0; i < scene.item_count && !failed; i++) {
            const DrawItem& it = scene.items[i];
            Shader* item_shader = it.unlit ? &unlit_s : lit;
            const uint8_t mat = (uint8_t)((it.alpha_cut > 0.0f ? 1 : 0) | (it.double_sided ? 2 : 0) |
                                          (it.detail_path && it.detail_path[0] && !it.unlit ? 4 : 0) | (it.mesh.instances ? 8 : 0) |
                                          (it.splat_path && it.splat_path[0] && !it.unlit ? 16 : 0));
            const ShaderSections* sec = it.shader_path && it.shader_path[0] ? sections_for(it.shader_path, scene) : nullptr;
            if (sec || mat) {
                // Hooks and material features (cut-out, two-sided): the built-in shader with them spliced in
                // (lights and all); else the file's full shader.
                Variant* v = nullptr;
                const bool hooks = sec && sec->hooks() && !hook_is_bad(sec->hook_id);
                const bool full = sec && sec->full() && !sec->hooks();
                if (hooks || (mat && !full)) {
                    v = lit_slot(ls.nd, ls.np, ls.ns, pf.key, gi_frame.on, hooks ? sec : nullptr, it.unlit, mat);
                    if (!v) {
                        if (gate.deferred) { failed = true; break; }
                        // A hook that does not compile: the object is drawn without it, with a warning.
                        snprintf(warning, sizeof warning, "shader %s: %s", it.shader_path, error);
                        error[0] = 0;
                        if (hooks) bad_hooks[bad_hook_next++ % 16] = sec->hook_id;
                        if (it.unlit && !unlit_s.sh && !use_shader(&unlit_s, false, pf.key)) { failed = true; break; }
                        if (it.unlit) set_post(unlit_s, scene.post);
                        if (!it.unlit && !lit) {
                            lit = lit_variant(ls.nd, ls.np, ls.ns, pf.key, gi_frame.on);
                            if (!lit) { failed = true; break; }
                            set_lit_frame(*lit, scene, ls);
                        }
                        item_shader = it.unlit ? &unlit_s : lit;
                    }
                }
                if (v) {
                    if (v->setup != frame + 1) {
                        if (v->unlit) set_post(v->shader, scene.post);
                        else set_lit_frame(v->shader, scene, ls);
                        v->setup = frame + 1;
                    }
                    item_shader = &v->shader;
                } else if (sec && sec->full() && !sec->hooks()) {
                    item_shader = custom_shader(it.shader_path, scene, it.mesh.instances != nullptr);
                }
                // An unreadable or broken file: drawn with the built-in look (sections_for warned).
            }
            if (!item_shader) { failed = true; break; }
            draw_item(it, *item_shader, scene, &failed);
        }
        if (!failed) {
            // The sky last, at the far plane: only uncovered pixels are shaded.
            fglDisable(gl, FGL_CULL_FACE);
            fglUseShader(gl, sky_s.sh);
            // The clouds' textures now: the items before rebound the texture units.
            set_cloud_uniforms(gl, sky_s.sh, cloud_frame, cloud_noise, cloud_weather);
            fglSetModel(gl, to_fgl(Mat4::identity()));
            fglDraw(gl, sky_buffer, 0, 3);
            if (submit() != 0) { set_error("FarcadeGL: submit failed", gl->error); failed = true; }
        } else {
            submit();
        }
        }   // !tier_done
        free_temps();
        if (failed) return false;
        double tr = now_ms();
        bool scaled = !banding && (rw != width || rh != height);
        uint32_t* target = banding ? dst : pixels;
        if (scaled) {
            size_t need = (size_t)rw * (size_t)rh;
            if (ipixels_cap < need) {
                free(ipixels);
                ipixels = (uint32_t*)malloc(need * 4);
                ipixels_cap = ipixels ? need : 0;
                if (!ipixels) { set_error("out of memory"); return false; }
            }
            target = ipixels;
        }
        int rr = fglReadPixels(gl, target, (uint32_t)rw * 4);
        stats.read_ms = now_ms() - tr;
        if (rr != 0) {
            set_error("FarcadeGL: readback failed", gl->error);
            return false;
        }
        double ts = now_ms();
        if (banding) {
            draw_particles(scene, dst, band_y0, rows, false);   // particles hook (bands)
            stats.ms = now_ms() - t0;
            return true;
        }
        // Auto exposure: meter the frame just drawn (XRGB), for the next one.
        if (scene.post.auto_exposure) {
            float l2 = AutoExposure::meter(target, rw, rh, false, scene.post.tonemap, pf.exposure_ev);
            float tgt = AutoExposure::target_for(l2, scene.post.auto_exposure_min, scene.post.auto_exposure_max);
            ae.step(tgt, scene.post.exposure_speed, dt);
            stats.meter_log2 = l2;
        } else {
            ae.reset();
        }
        // XRGB (blue in the low byte) to RGBA (red in the low byte), opaque; upscaled from the internal size.
        upscale_xrgb_to_rgba(target, rw, rh, pixels, width, height);
        stats.swizzle_ms = now_ms() - ts;
        draw_particles(scene, pixels, 0, height, true);         // particles hook
        if (scene.screen_shader_count > 0) {
            double tss = now_ms();
            apply_screen_shaders(scene, dt);
            stats.screen_ms = now_ms() - tss;
        }
        stats.ms = now_ms() - t0;
        last_render_end_ms = now_ms();
        if (settings.dynamic_resolution) dyn.update((float)stats.ms, settings.target_frame_ms, settings.min_render_scale, settings.render_scale);
        return true;
    }

    void destroy_gl_objects() {
        if (gl) {
            free_temps();
            forget_all();
            for (Variant& v : variants) { if (v.used) drop(&v.shader); v.used = false; }
            for (int i = 0; i < 2; i++) { drop(&unlit[i]); drop(&sky[i]); }
            for (CustomShaderEntry& e : custom_shaders) { drop(&e.shader); e.path[0] = 0; }
            for (SectionsEntry& e : sections) { free_shader_sections(&e.s); e = SectionsEntry(); }
            for (ScreenShader& e : screen_progs) { drop(&e.shader); e = ScreenShader(); }
            if (screen_tex) fglDestroyTexture(gl, screen_tex);
            screen_tex = 0;
            screen_tex_w = screen_tex_h = 0;
            for (TextureEntry& e : textures) {
                if (e.texture && !e.missing) fglDestroyTexture(gl, e.texture);     // missing ones share white_texture
                e = TextureEntry();
            }
            if (white_texture) fglDestroyTexture(gl, white_texture);
            white_texture = 0;
            if (zero_tex) fglDestroyTexture(gl, zero_tex);
            zero_tex = 0;
            if (gi_tex) fglDestroyTexture(gl, gi_tex);
            gi_tex = 0;
            gi_started = false;
            if (cloud_noise) fglDestroyTexture(gl, cloud_noise);
            if (cloud_weather) fglDestroyTexture(gl, cloud_weather);
            cloud_noise = cloud_weather = 0;
            gi.reset();
            if (sky_buffer) fglDestroyBuffer(gl, sky_buffer);
            sky_buffer = 0;
            tier.release(gl);
            fglDestroyContext(gl);
            gl = nullptr;
        }
        free(gi_pixels);
        gi_pixels = nullptr;
        free(ipixels);
        ipixels = nullptr;
        ipixels_cap = 0;
        free(screen_buf);
        screen_buf = nullptr;
        screen_cap = 0;
    }
};

Renderer::Renderer() = default;
Renderer::~Renderer() { shutdown(); }

bool Renderer::init(int width, int height) {
    shutdown();
    if (width < 1 || height < 1 || width > 4096 || height > 4096) {
        impl_ = new Impl();
        impl_->settings = settings_;
        impl_->set_error("render size out of range (1..4096)");
        return false;
    }
    impl_ = new Impl();
    impl_->settings = settings_;
    Impl& m = *impl_;
    m.width = width;
    m.height = height;
    if (!fglHasShaders()) { m.set_error("FarcadeGL: the GPU has no shader support"); return false; }
    {
        syscall_gpu_info_t info;
        if (fglGetDeviceInfo(&info) == 0) {
            m.hw = (info.caps & FGPU_CAP_HW_3D) != 0;
            m.caps = DeviceCaps::from_abi(info.caps, info.backend);
            snprintf(m.backend, sizeof m.backend, "%s", info.backend);
        }
    }
    m.scratch = (float*)malloc((size_t)kUploadSlice * kVertexBytes);
    m.pixels = (uint32_t*)calloc((size_t)width * (size_t)height, 4);
    if (!m.scratch || !m.pixels) { m.set_error("out of memory"); return false; }
    double t0 = now_ms();
    bool ok = m.make_context(width, height) && m.make_shaders();
    m.init_ms = now_ms() - t0;
    return ok;
}

double Renderer::init_ms() const { return impl_ ? impl_->init_ms : 0; }
double Renderer::init_shader_ms() const { return impl_ ? impl_->init_shader_ms : 0; }

void Renderer::shutdown() {
    if (!impl_) return;
    impl_->destroy_gl_objects();
    free(impl_->scratch);
    free(impl_->occluders);
    free(impl_->pixels);
    delete impl_;
    impl_ = nullptr;
}

bool Renderer::ready() const { return impl_ && impl_->gl && impl_->sky_buffer; }

bool Renderer::resize(int width, int height) {
    if (!impl_) return init(width, height);
    Impl& m = *impl_;
    if (width < 1 || height < 1 || width > 4096 || height > 4096) {
        m.set_error("render size out of range (1..4096)");
        return false;
    }
    if (m.gl && width == m.width && height == m.height) return true;
    uint32_t* px = (uint32_t*)calloc((size_t)width * (size_t)height, 4);
    if (!px) { m.set_error("out of memory"); return false; }
    // Buffers and shaders belong to the device, not to the context: only the
    // surfaces are recreated.
    // The GPU tier keeps its programs: the editor resizes whenever the camera starts or stops moving.
    if (m.gl) { m.tier.release_targets(); fglDestroyContext(m.gl); }
    m.gl = nullptr;
    free(m.pixels);
    m.pixels = px;
    m.width = width;
    m.height = height;
    return m.make_context(width, height);
}

bool Renderer::render_rows(const RenderScene& scene, int y0, int rows, uint32_t* dst) {
    if (!ready()) {
        if (impl_ && !impl_->error[0]) impl_->set_error("the renderer is not initialised");
        return false;
    }
    if (!dst || rows < 1 || y0 < 0 || y0 + rows > impl_->height) {
        impl_->set_error("render_rows: rows outside the image");
        return false;
    }
    CompileGate& g = impl_->gate;
    g.deferred = false;
    g.frame_compiles = 0;
    g.deadline = now_ms() + g.budget_ms;
    impl_->tier.set_gate(&g);
    return impl_->render(scene, y0, rows, dst);
}

bool Renderer::render(const RenderScene& scene) {
    if (!ready()) {
        if (impl_ && !impl_->error[0]) impl_->set_error("the renderer is not initialised");
        return false;
    }
    CompileGate& g = impl_->gate;
    g.deferred = false;
    g.frame_compiles = 0;
    g.deadline = now_ms() + g.budget_ms;
    impl_->tier.set_gate(&g);
    return impl_->render(scene);
}

ShaderCacheInfo shader_cache_info() {
    fgl_shader_cache_stats_t s;
    fglShaderCacheStats(&s);
    ShaderCacheInfo i;
    i.enabled = s.enabled != 0;
    i.entries = s.entries;
    i.hits = s.hits;
    i.misses = s.misses;
    i.bytes = s.bytes;
    i.limit = s.limit;
    return i;
}
void shader_cache_clear() { fglShaderCacheClear(); }

void Renderer::set_compile_budget(double budget_ms) {
    if (!impl_) return;
    impl_->gate.budget_ms = budget_ms > 0 ? budget_ms : 0;
    impl_->gate.total = 0;
    impl_->gate.deferred = false;
}
bool Renderer::compiling() const { return impl_ && impl_->gate.deferred; }
int Renderer::shaders_compiled() const { return impl_ ? impl_->gate.total : 0; }
bool Renderer::uses_gpu_tier() const { return impl_ && impl_->tier_ran; }

const uint32_t* Renderer::pixels() const { return impl_ ? impl_->pixels : nullptr; }
int Renderer::width() const { return impl_ ? impl_->width : 0; }
int Renderer::height() const { return impl_ ? impl_->height : 0; }
const char* Renderer::error() const { return impl_ ? impl_->error : "the renderer is not initialised"; }

const char* Renderer::take_warning() {
    static char out[256];
    if (!impl_ || !impl_->warning[0]) return nullptr;
    snprintf(out, sizeof out, "%s", impl_->warning);
    impl_->warning[0] = 0;
    return out;
}

const RendererStats& Renderer::stats() const {
    static const RendererStats none;
    return impl_ ? impl_->stats : none;
}

// ---- quality settings (graphics_settings.h)

void Renderer::set_settings(const GraphicsSettings& s) {
    settings_ = s;
    if (impl_) impl_->settings = s;
}

const GraphicsSettings& Renderer::settings() const { return settings_; }

GraphicsFeatures Renderer::features() const {
    if (impl_) return impl_->feature_set();
    return make_features(DeviceCaps(), settings_);      // before init: no backend known
}

const char* Renderer::backend() const { return impl_ ? impl_->backend : ""; }
const DeviceCaps& Renderer::caps() const {
    static const DeviceCaps none;
    return impl_ ? impl_->caps : none;
}

const GpuTierStats& Renderer::gpu_tier_stats() const {
    static const GpuTierStats none;
    return impl_ && impl_->tier_ran ? impl_->tier.stats() : none;   // zeros after a base tier frame
}
int Renderer::gpu_tier_surfaces() const { return impl_ ? impl_->tier.live_surfaces() : 0; }
int Renderer::gpu_tier_programs() const { return impl_ ? impl_->tier.live_programs() : 0; }

void Renderer::forget_meshes() {
    if (impl_ && impl_->gl) impl_->forget_all();
}

}  // namespace fe::gfx
