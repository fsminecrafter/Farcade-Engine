// mofconv: convert glTF / OBJ models to .mof and inspect .mof files.
//
//   mofconv input.(gltf|glb|obj) output.mof [--info] [--max-triangles N] [--lods N1,N2,...]
//   mofconv --info file.mof
//
// --max-triangles N  reduces the model to about N triangles (engine/mof/simplify.h)
// --lods N1,N2       also writes output_lod1.mof, output_lod2.mof ... with about N1, N2 ... triangles
//                    (terrain foliage switches to them with distance, docs/terrain.md)
// --alpha NAME=FILE  materials whose name contains NAME get FILE (a grey image) as the alpha of their base
//                    color texture and an alpha mask (cutoff 0.5): leaf cards whose alpha comes as a separate
//                    map (Poly Haven's <part>_alpha). Repeatable.
// --max-texture N    textures larger than N pixels a side are halved until they fit (box filter); opaque
//                    ones are stored as JPEG, ones with alpha as PNG
// --split            one file per root node with a mesh (variants laid out side by side in one asset), each
//                    moved to the origin and holding only its own materials and textures: output_0.mof,
//                    output_1.mof ... (with their LODs output_0_lod1.mof ...)
// --cards N          leaves (alpha mask parts) become card clouds: cells of leaves drawn into tiles of one
//                    picture (N pixels a side for the full model, halved per LOD), one card per cell, within
//                    --max-triangles / --lods; trunk and branches are reduced as usual (film-quality trees)
// --impostor N       also writes the next LOD file (after the --lods ones) as an impostor: crossed cards with
//                    a picture of the model from the side and from above, N pixels a view (far trees)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <vector>
#include <algorithm>

#include "mof/mof.h"
#include "mof/mof_import.h"
#include "mof/simplify.h"
#include "stb/stb_image.h"
#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb/stb_image_write.h"
#include "mof_info.h"

static bool ends_with(const char* s, const char* suffix) {
    size_t a = strlen(s), b = strlen(suffix);
    if (a < b) return false;
    for (size_t i = 0; i < b; i++) {
        char c = s[a - b + i];
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        if (c != suffix[i]) return false;
    }
    return true;
}

static int show_info_file(const char* path) {
    FILE* fp = fopen(path, "rb");
    if (!fp) { fprintf(stderr, "mofconv: cannot open %s\n", path); return 1; }
    fseek(fp, 0, SEEK_END);
    long n = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (n < 0) { fclose(fp); return 1; }
    size_t cap = ((size_t)n + 16) & ~(size_t)15;
    void* buf = aligned_alloc(16, cap ? cap : 16);  // reader needs a 16-byte aligned buffer
    if (!buf || fread(buf, 1, (size_t)n, fp) != (size_t)n) { fprintf(stderr, "mofconv: read error\n"); fclose(fp); free(buf); return 1; }
    fclose(fp);
    mof_file f;
    char err[256];
    if (!mof_open(buf, (size_t)n, &f, err, sizeof err)) {
        fprintf(stderr, "mofconv: %s: invalid .mof: %s\n", path, err);
        free(buf);
        return 1;
    }
    printf("%s\n", path);
    mof_print_info(&f, stdout);
    free(buf);
    return 0;
}

static void* read_all(const char* path, size_t* n) {
    FILE* f = fopen(path, "rb");
    if (!f) return nullptr;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    void* b = sz > 0 ? malloc((size_t)sz) : nullptr;
    if (b && fread(b, 1, (size_t)sz, f) != (size_t)sz) { free(b); b = nullptr; }
    fclose(f);
    *n = b ? (size_t)sz : 0;
    return b;
}

static void png_out(void* ctx, void* data, int n) {
    uint8_t** pp = (uint8_t**)ctx;
    size_t have = pp[1] ? *(size_t*)pp[1] : 0;
    uint8_t* nb = (uint8_t*)realloc(pp[0], have + (size_t)n);
    if (!nb) return;
    memcpy(nb + have, data, (size_t)n);
    pp[0] = nb;
    *(size_t*)pp[1] = have + (size_t)n;
}

// Puts `alpha_path` into the base color texture of every material whose name contains `name` (as a PNG) and
// makes the material an alpha mask. The new texture data is kept in `keep` until the model is written.
static int apply_alpha(mof_wdesc* d, const char* name, const char* alpha_path, void** keep, int* nkeep) {
    size_t an = 0;
    void* ab = read_all(alpha_path, &an);
    int aw = 0, ah = 0, ac = 0;
    uint8_t* alpha = ab ? stbi_load_from_memory((const uint8_t*)ab, (int)an, &aw, &ah, &ac, 1) : nullptr;
    free(ab);
    if (!alpha) { fprintf(stderr, "mofconv: cannot read the alpha map %s\n", alpha_path); return -1; }
    int done = 0;
    mof_wmaterial* mats = (mof_wmaterial*)d->materials;
    mof_wtexture* texs = (mof_wtexture*)d->textures;
    for (uint32_t m = 0; m < d->material_count; m++) {
        if (!mats[m].name || !strstr(mats[m].name, name)) continue;
        int t = mats[m].tex[MOF_SLOT_BASE_COLOR].texture;
        if (t < 0 || (uint32_t)t >= d->texture_count) continue;
        mof_wtexture& tx = texs[t];
        int w = 0, h = 0, c = 0;
        uint8_t* rgba = nullptr;
        if (tx.codec == MOF_TEX_RAW_RGBA8) {
            w = (int)tx.width; h = (int)tx.height;
            rgba = (uint8_t*)malloc((size_t)w * h * 4);
            if (rgba) memcpy(rgba, tx.data, (size_t)w * h * 4);
        } else {
            rgba = stbi_load_from_memory(tx.data, (int)tx.data_size, &w, &h, &c, 4);
        }
        if (!rgba) continue;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                int sx = x * aw / w, sy = y * ah / h;
                rgba[((size_t)y * w + x) * 4 + 3] = alpha[(size_t)sy * aw + sx];
            }
        uint8_t* png = nullptr;
        size_t png_n = 0;
        uint8_t* ctx[2] = { nullptr, (uint8_t*)&png_n };
        stbi_write_png_to_func(png_out, ctx, w, h, 4, rgba, w * 4);
        png = ctx[0];
        if (tx.codec == MOF_TEX_RAW_RGBA8) free(rgba); else stbi_image_free(rgba);
        if (!png) continue;
        keep[(*nkeep)++] = png;
        tx.codec = MOF_TEX_PNG;
        tx.width = (uint32_t)w; tx.height = (uint32_t)h; tx.mip_count = 1;
        tx.data = png; tx.data_size = png_n;
        mats[m].alpha_mode = MOF_ALPHA_MASK;
        mats[m].alpha_cutoff = 0.5f;
        mats[m].double_sided = 1;
        done++;
        printf("alpha: %s <- %s\n", mats[m].name, alpha_path);
    }
    stbi_image_free(alpha);
    return done;
}

// Halves every texture larger than `max_side` until it fits. New data is kept in `keep`.
static void shrink_textures(mof_wdesc* d, int max_side, void** keep, int* nkeep, int cap) {
    mof_wtexture* texs = (mof_wtexture*)d->textures;
    for (uint32_t t = 0; t < d->texture_count && *nkeep < cap; t++) {
        mof_wtexture& tx = texs[t];
        if ((int)tx.width <= max_side && (int)tx.height <= max_side && tx.width && tx.height) continue;
        int w = 0, h = 0, c = 0;
        uint8_t* px;
        if (tx.codec == MOF_TEX_RAW_RGBA8) {
            w = (int)tx.width; h = (int)tx.height;
            px = (uint8_t*)malloc((size_t)w * h * 4);
            if (px) memcpy(px, tx.data, (size_t)w * h * 4);
        } else {
            px = stbi_load_from_memory(tx.data, (int)tx.data_size, &w, &h, &c, 4);
        }
        if (!px) continue;
        while ((w > max_side || h > max_side) && w > 1 && h > 1) {
            int nw = w / 2, nh = h / 2;
            for (int y = 0; y < nh; y++)
                for (int x = 0; x < nw; x++)
                    for (int k = 0; k < 4; k++) {
                        int sum = px[((size_t)(2 * y) * w + 2 * x) * 4 + k] + px[((size_t)(2 * y) * w + 2 * x + 1) * 4 + k] +
                                  px[((size_t)(2 * y + 1) * w + 2 * x) * 4 + k] + px[((size_t)(2 * y + 1) * w + 2 * x + 1) * 4 + k];
                        px[((size_t)y * nw + x) * 4 + k] = (uint8_t)((sum + 2) / 4);
                    }
            w = nw;
            h = nh;
        }
        bool alpha = false;
        for (size_t i = 0; i < (size_t)w * h && !alpha; i++) alpha = px[i * 4 + 3] < 250;
        size_t out_n = 0;
        uint8_t* ctx[2] = { nullptr, (uint8_t*)&out_n };
        if (alpha) stbi_write_png_to_func(png_out, ctx, w, h, 4, px, w * 4);
        else stbi_write_jpg_to_func(png_out, ctx, w, h, 4, px, 90);
        free(px);
        if (!ctx[0]) continue;
        keep[(*nkeep)++] = ctx[0];
        tx.codec = alpha ? MOF_TEX_PNG : MOF_TEX_JPEG;
        tx.width = (uint32_t)w; tx.height = (uint32_t)h; tx.mip_count = 1;
        tx.data = ctx[0];
        tx.data_size = out_n;
    }
}

// One root node's mesh as a model of its own at the origin, with only the materials and textures it uses.
// The arrays live in `parts` (freed by the caller).
struct SplitDesc {
    mof_wdesc d;
    mof_wmesh mesh;
    mof_wnode node;
    mof_wsubmesh* subs = nullptr;
    mof_wmaterial* mats = nullptr;
    mof_wtexture* texs = nullptr;
    ~SplitDesc() { free(subs); free(mats); free(texs); }
};

static bool split_node(const mof_wdesc* in, uint32_t node, SplitDesc* out) {
    const mof_wnode& n = in->nodes[node];
    if (n.mesh < 0 || (uint32_t)n.mesh >= in->mesh_count) return false;
    out->d = *in;
    out->mesh = in->meshes[n.mesh];
    out->node = n;
    out->node.parent = -1;
    out->node.mesh = 0;
    out->node.translation[0] = out->node.translation[1] = out->node.translation[2] = 0.0f;
    int* mat_map = (int*)malloc(sizeof(int) * (in->material_count + 1));
    int* tex_map = (int*)malloc(sizeof(int) * (in->texture_count + 1));
    for (uint32_t i = 0; i < in->material_count; i++) mat_map[i] = -1;
    for (uint32_t i = 0; i < in->texture_count; i++) tex_map[i] = -1;
    uint32_t nsub = out->mesh.submesh_count ? out->mesh.submesh_count : 0;
    out->subs = (mof_wsubmesh*)malloc(sizeof(mof_wsubmesh) * (nsub ? nsub : 1));
    out->mats = (mof_wmaterial*)malloc(sizeof(mof_wmaterial) * (in->material_count ? in->material_count : 1));
    out->texs = (mof_wtexture*)malloc(sizeof(mof_wtexture) * (in->texture_count ? in->texture_count : 1));
    uint32_t nm = 0, nt = 0;
    for (uint32_t k = 0; k < nsub; k++) {
        out->subs[k] = out->mesh.submeshes[k];
        int m = out->subs[k].material;
        if (m < 0 || (uint32_t)m >= in->material_count) continue;
        if (mat_map[m] < 0) {
            mat_map[m] = (int)nm;
            mof_wmaterial mat = in->materials[m];
            for (int sl = 0; sl < (int)MOF_SLOT_COUNT; sl++) {
                int t = mat.tex[sl].texture;
                if (t < 0 || (uint32_t)t >= in->texture_count) continue;
                if (tex_map[t] < 0) { tex_map[t] = (int)nt; out->texs[nt++] = in->textures[t]; }
                mat.tex[sl].texture = tex_map[t];
            }
            out->mats[nm++] = mat;
        }
        out->subs[k].material = mat_map[m];
    }
    free(mat_map);
    free(tex_map);
    out->mesh.submeshes = nsub ? out->subs : nullptr;
    out->d.mesh_count = 1; out->d.meshes = &out->mesh;
    out->d.material_count = nm; out->d.materials = out->mats;
    out->d.texture_count = nt; out->d.textures = out->texs;
    out->d.node_count = 1; out->d.nodes = &out->node;
    out->d.bone_count = 0; out->d.bones = nullptr;
    return true;
}

static void usage() {
    fprintf(stderr,
            "usage: mofconv input.(gltf|glb|obj) output.mof [--info] [--max-triangles N] [--lods N1,N2,...]\n"
            "       mofconv --info file.mof\n");
}

// Writes desc reduced to about `triangles` (0 = as it is) to path.
static bool write_reduced(const mof_wdesc* desc, uint64_t triangles, const char* path) {
    mof_simplified red;
    memset(&red, 0, sizeof red);
    const mof_wdesc* use = desc;
    char err[512];
    uint64_t have = mof_desc_triangles(desc);
    if (triangles && have > triangles) {
        if (!mof_simplify(desc, (float)((double)triangles / (double)have), &red, err, sizeof err)) {
            fprintf(stderr, "mofconv: simplify: %s\n", err);
            return false;
        }
        use = &red.desc;
        printf("%s: %llu -> %llu triangles\n", path, (unsigned long long)red.triangles_before, (unsigned long long)red.triangles_after);
    }
    mof_buffer buf;
    bool ok = mof_write(use, &buf, err, sizeof err);
    mof_simplified_free(&red);
    if (!ok) { fprintf(stderr, "mofconv: write failed: %s\n", err); return false; }
    FILE* fp = fopen(path, "wb");
    if (!fp || fwrite(buf.data, 1, buf.size, fp) != buf.size) {
        fprintf(stderr, "mofconv: cannot write %s\n", path);
        if (fp) fclose(fp);
        mof_buffer_free(&buf);
        return false;
    }
    fclose(fp);
    printf("wrote %s (%zu bytes)\n", path, buf.size);
    mof_buffer_free(&buf);
    return true;
}


// ---- impostors: a far LOD of crossed cards with a picture of the model (--impostor N)

namespace {

struct Img {
    int w = 0, h = 0;
    uint8_t* px = nullptr;                  // RGBA
};

// Rotates v by the unit quaternion q (x, y, z, w).
void quat_rotate(const float q[4], const float v[3], float o[3]) {
    float tx = 2.0f * (q[1] * v[2] - q[2] * v[1]), ty = 2.0f * (q[2] * v[0] - q[0] * v[2]), tz = 2.0f * (q[0] * v[1] - q[1] * v[0]);
    o[0] = v[0] + q[3] * tx + (q[1] * tz - q[2] * ty);
    o[1] = v[1] + q[3] * ty + (q[2] * tx - q[0] * tz);
    o[2] = v[2] + q[3] * tz + (q[0] * ty - q[1] * tx);
}

struct Tri { float p[3][3], n[3][3], uv[3][2]; int mat; };

// The model's triangles in model space (node rotation and scale applied, as the engine draws them).
std::vector<Tri> gather(const mof_wdesc* d) {
    std::vector<Tri> out;
    for (uint32_t ni = 0; ni < d->node_count; ni++) {
        const mof_wnode& nd = d->nodes[ni];
        if (nd.mesh < 0 || (uint32_t)nd.mesh >= d->mesh_count) continue;
        const mof_wmesh& m = d->meshes[nd.mesh];
        mof_wsubmesh whole = { 0, m.index_count, -1 };
        const mof_wsubmesh* subs = m.submesh_count ? m.submeshes : &whole;
        uint32_t ns = m.submesh_count ? m.submesh_count : 1;
        for (uint32_t si = 0; si < ns; si++)
            for (uint32_t i = subs[si].first_index; i + 2 < subs[si].first_index + subs[si].index_count; i += 3) {
                Tri t;
                t.mat = subs[si].material;
                for (int k = 0; k < 3; k++) {
                    uint32_t v = m.indices ? m.indices[i + k] : i + k;
                    float sp[3] = { m.positions[v * 3] * nd.scale[0], m.positions[v * 3 + 1] * nd.scale[1], m.positions[v * 3 + 2] * nd.scale[2] };
                    quat_rotate(nd.rotation, sp, t.p[k]);
                    for (int c = 0; c < 3; c++) t.p[k][c] += nd.translation[c];
                    float sn[3] = { 0, 1, 0 };
                    if (m.normals) { sn[0] = m.normals[v * 3]; sn[1] = m.normals[v * 3 + 1]; sn[2] = m.normals[v * 3 + 2]; }
                    quat_rotate(nd.rotation, sn, t.n[k]);
                    t.uv[k][0] = m.uv0 ? m.uv0[v * 2] : 0.0f;
                    t.uv[k][1] = m.uv0 ? m.uv0[v * 2 + 1] : 0.0f;
                }
                out.push_back(t);
            }
    }
    return out;
}

// An orthographic view: a point p lands at u = dot(p - o, ax) across (lo[0] .. hi[0]) and v = dot(p - o, ay)
// up (hi[1] at the top of the picture), at depth dot(p - o, az) (larger is nearer).
struct Proj {
    float o[3] = { 0, 0, 0 }, ax[3] = { 1, 0, 0 }, ay[3] = { 0, 1, 0 }, az[3] = { 0, 0, 1 };
    float lo[2] = { -1, -1 }, hi[2] = { 1, 1 };
};

float pdot(const float* a, const float* p, const float* o) { return a[0] * (p[0] - o[0]) + a[1] * (p[1] - o[1]) + a[2] * (p[2] - o[2]); }

// Renders the triangles into a w x h RGBA picture through `pj`, 2 x 2 samples a pixel; leaf cards are cut by
// their texture's alpha; the colour gets a soft light from the front and above. Empty pixels take the colour
// of their neighbours (no dark fringes when the engine filters the picture).
// `any`: a pixel is solid when any of its samples is (thin needles in small tiles), else by its share.
void render_view(const Tri* const* tris, size_t ntris, const mof_wdesc* d, std::vector<Img>& texs, const Proj& pj, uint8_t* out, int w, int h,
                 int stride, bool any = false) {
    const int S = 2, W = w * S, H = h * S;
    std::vector<float> z((size_t)W * H, -1e30f);
    std::vector<uint8_t> col((size_t)W * H * 4, 0);
    const float L[3] = { 0.35f, 0.75f, 0.55f };
    for (size_t ti = 0; ti < ntris; ti++) {
        const Tri& t = *tris[ti];
        const mof_wmaterial* mat = t.mat >= 0 && (uint32_t)t.mat < d->material_count ? &d->materials[t.mat] : nullptr;
        const Img* tex = nullptr;
        if (mat) {
            int ti = mat->tex[MOF_SLOT_BASE_COLOR].texture;
            if (ti >= 0 && (size_t)ti < texs.size() && texs[ti].px) tex = &texs[ti];
        }
        bool cut = mat && mat->alpha_mode != MOF_ALPHA_OPAQUE;
        float cutoff = mat && mat->alpha_cutoff > 0 ? mat->alpha_cutoff : 0.5f;
        float sx[3], sy[3], sz[3];
        for (int k = 0; k < 3; k++) {
            sx[k] = (pdot(pj.ax, t.p[k], pj.o) - pj.lo[0]) / (pj.hi[0] - pj.lo[0]) * (float)W;
            sy[k] = (pj.hi[1] - pdot(pj.ay, t.p[k], pj.o)) / (pj.hi[1] - pj.lo[1]) * (float)H;
            sz[k] = pdot(pj.az, t.p[k], pj.o);
        }
        float area = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (sy[1] - sy[0]);
        if (area == 0.0f) continue;
        int x0 = (int)fmaxf(0, floorf(fminf(sx[0], fminf(sx[1], sx[2])))), x1 = (int)fminf((float)W - 1, ceilf(fmaxf(sx[0], fmaxf(sx[1], sx[2]))));
        int y0 = (int)fmaxf(0, floorf(fminf(sy[0], fminf(sy[1], sy[2])))), y1 = (int)fminf((float)H - 1, ceilf(fmaxf(sy[0], fmaxf(sy[1], sy[2]))));
        for (int y = y0; y <= y1; y++)
            for (int x = x0; x <= x1; x++) {
                float px = (float)x + 0.5f, py = (float)y + 0.5f;
                float b0 = ((sx[1] - px) * (sy[2] - py) - (sx[2] - px) * (sy[1] - py)) / area;
                float b1 = ((sx[2] - px) * (sy[0] - py) - (sx[0] - px) * (sy[2] - py)) / area;
                float b2 = 1.0f - b0 - b1;
                if (b0 < 0 || b1 < 0 || b2 < 0) continue;
                float depth = b0 * sz[0] + b1 * sz[1] + b2 * sz[2];
                size_t at = (size_t)y * W + x;
                if (depth <= z[at]) continue;
                float c[4] = { 1, 1, 1, 1 };
                if (tex) {
                    float u = b0 * t.uv[0][0] + b1 * t.uv[1][0] + b2 * t.uv[2][0], v = b0 * t.uv[0][1] + b1 * t.uv[1][1] + b2 * t.uv[2][1];
                    u -= floorf(u); v -= floorf(v);
                    int tx = (int)(u * (float)tex->w) % tex->w, ty = (int)(v * (float)tex->h) % tex->h;
                    const uint8_t* tp = tex->px + ((size_t)ty * tex->w + tx) * 4;
                    for (int k = 0; k < 4; k++) c[k] = (float)tp[k] / 255.0f;
                }
                if (cut && c[3] < cutoff) continue;
                float n[3];
                for (int k = 0; k < 3; k++) n[k] = b0 * t.n[0][k] + b1 * t.n[1][k] + b2 * t.n[2][k];
                float nl = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                float ndl = nl > 0 ? (n[0] * L[0] + n[1] * L[1] + n[2] * L[2]) / nl : 0.5f;
                float shade = 0.45f + 0.55f * fabsf(ndl);
                z[at] = depth;
                uint8_t* o = &col[at * 4];
                for (int k = 0; k < 3; k++) {
                    float bc = mat ? mat->base_color[k] : 1.0f;
                    float v = c[k] * bc * shade;
                    o[k] = (uint8_t)(fminf(v, 1.0f) * 255.0f + 0.5f);
                }
                o[3] = 255;
            }
    }
    // Down to w x h: the alpha is the share of samples drawn, the colour their average.
    std::vector<uint8_t> img((size_t)w * h * 4, 0);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int cov = 0, sum[3] = { 0, 0, 0 };
            for (int j = 0; j < S; j++)
                for (int i = 0; i < S; i++) {
                    const uint8_t* c = &col[(((size_t)(y * S + j)) * W + (x * S + i)) * 4];
                    if (!c[3]) continue;
                    cov++;
                    for (int k = 0; k < 3; k++) sum[k] += c[k];
                }
            uint8_t* o = &img[((size_t)y * w + x) * 4];
            if (cov) for (int k = 0; k < 3; k++) o[k] = (uint8_t)(sum[k] / cov);
            o[3] = any ? (cov ? 255 : 0) : (uint8_t)(cov * 255 / (S * S));
        }
    // Bleed the colour into empty pixels.
    for (int pass = 0; pass < 6; pass++) {
        std::vector<uint8_t> next = img;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                uint8_t* o = &next[((size_t)y * w + x) * 4];
                if (img[((size_t)y * w + x) * 4 + 3] || (o[0] | o[1] | o[2])) continue;
                int n = 0, sum[3] = { 0, 0, 0 };
                for (int j = -1; j <= 1; j++)
                    for (int i = -1; i <= 1; i++) {
                        int xx = x + i, yy = y + j;
                        if (xx < 0 || yy < 0 || xx >= w || yy >= h) continue;
                        const uint8_t* c = &img[((size_t)yy * w + xx) * 4];
                        if (!(c[3] || c[0] || c[1] || c[2])) continue;
                        n++;
                        for (int k = 0; k < 3; k++) sum[k] += c[k];
                    }
                if (n) for (int k = 0; k < 3; k++) o[k] = (uint8_t)(sum[k] / n);
            }
        img.swap(next);
    }
    for (int y = 0; y < h; y++) memcpy(out + (size_t)y * stride, &img[(size_t)y * w * 4], (size_t)w * 4);
}

}  // namespace

// Writes the impostor of `d` to path: three crossed upright cards showing the model from the side and one
// level card at the crown showing it from above (it fills in when the camera looks down), all from one
// picture `size` pixels wide per view (alpha mask; each card has both windings and normals up, so every
// card is lit alike from any side).
static bool write_impostor(const mof_wdesc* d, int size, const char* path) {
    std::vector<Tri> tris = gather(d);
    if (tris.empty()) return true;
    float mn[3] = { 1e30f, 1e30f, 1e30f }, mx[3] = { -1e30f, -1e30f, -1e30f }, r = 0;
    for (const Tri& t : tris)
        for (int k = 0; k < 3; k++) {
            for (int c = 0; c < 3; c++) { mn[c] = fminf(mn[c], t.p[k][c]); mx[c] = fmaxf(mx[c], t.p[k][c]); }
            r = fmaxf(r, sqrtf(t.p[k][0] * t.p[k][0] + t.p[k][2] * t.p[k][2]));
        }
    float hgt = mx[1] - mn[1];
    if (r <= 0 || hgt <= 0) return true;
    // Decoded base colour textures.
    std::vector<Img> texs(d->texture_count);
    for (uint32_t i = 0; i < d->texture_count; i++) {
        const mof_wtexture& t = d->textures[i];
        bool used = false;
        for (uint32_t m = 0; m < d->material_count; m++) used |= d->materials[m].tex[MOF_SLOT_BASE_COLOR].texture == (int)i;
        if (!used) continue;
        if (t.codec == MOF_TEX_RAW_RGBA8) {
            texs[i].w = (int)t.width; texs[i].h = (int)t.height;
            texs[i].px = (uint8_t*)malloc((size_t)t.width * t.height * 4);
            if (texs[i].px) memcpy(texs[i].px, t.data, (size_t)t.width * t.height * 4);
        } else {
            int c = 0;
            texs[i].px = stbi_load_from_memory(t.data, (int)t.data_size, &texs[i].w, &texs[i].h, &c, 4);
        }
    }
    // The picture: the side view on the left (size x side_h), the top view on the right (size x size).
    int side_h = (int)((float)size * hgt / (2.0f * r) + 0.5f);
    if (side_h < 8) side_h = 8;
    if (side_h > 4 * size) side_h = 4 * size;
    int pw = size * 2, ph = side_h > size ? side_h : size;
    std::vector<uint8_t> pic((size_t)pw * ph * 4, 0);
    std::vector<const Tri*> all(tris.size());
    for (size_t i = 0; i < tris.size(); i++) all[i] = &tris[i];
    Proj side;
    side.lo[0] = -r; side.hi[0] = r; side.lo[1] = mn[1]; side.hi[1] = mx[1];
    render_view(all.data(), all.size(), d, texs, side, pic.data(), size, side_h, pw * 4);
    // top view: x across, -z up the picture... north (-z) at the top, depth along y
    Proj top;
    top.ay[0] = 0; top.ay[1] = 0; top.ay[2] = -1;
    top.az[0] = 0; top.az[1] = 1; top.az[2] = 0;
    top.lo[0] = -r; top.hi[0] = r; top.lo[1] = -r; top.hi[1] = r;
    render_view(all.data(), all.size(), d, texs, top, pic.data() + (size_t)size * 4, size, size, pw * 4);
    for (Img& t : texs) { if (t.px) free(t.px); }
    uint8_t* png = nullptr;
    size_t png_n = 0;
    void* ctx[2] = { nullptr, &png_n };
    stbi_write_png_to_func(png_out, ctx, pw, ph, 4, pic.data(), pw * 4);
    png = (uint8_t*)ctx[0];
    if (!png) { fprintf(stderr, "mofconv: impostor: cannot encode the picture\n"); return false; }
    // The cards.
    const float su = 0.5f, sv = (float)side_h / (float)ph, tv = (float)size / (float)ph;
    float pos[32 * 3], nrm[32 * 3], uv[32 * 2];
    uint32_t idx[48];
    int nv = 0, ni = 0;
    // A card is a quad seen from both sides with culling on: each side its own 4 vertices, so each side has its
    // own normal (a double-sided material would turn a normal towards the camera, down for the part of the card
    // above the camera). An upright card's sides face out, tilted up a little: lit like a crown from the sun's
    // side, darker against the sun, and no grazing highlight from a low sun (an up normal gives a bright one).
    auto card = [&](const float c[4][3], const float t[4][2], bool level) {
        for (int side = 0; side < 2; side++) {
            float e1[3], e2[3], n[3];
            for (int k = 0; k < 3; k++) { e1[k] = c[1][k] - c[0][k]; e2[k] = c[2][k] - c[0][k]; }
            n[0] = e1[1] * e2[2] - e1[2] * e2[1];
            n[1] = e1[2] * e2[0] - e1[0] * e2[2];
            n[2] = e1[0] * e2[1] - e1[1] * e2[0];
            if (side) { n[0] = -n[0]; n[1] = -n[1]; n[2] = -n[2]; }
            float l = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
            if (level || l <= 0.0f) { n[0] = 0; n[1] = 1; n[2] = 0; }
            else { n[0] = n[0] / l * 0.8f; n[1] = 0.6f; n[2] = n[2] / l * 0.8f; }
            uint32_t b = (uint32_t)nv;
            for (int v = 0; v < 4; v++) {
                for (int k = 0; k < 3; k++) { pos[nv * 3 + k] = c[v][k]; nrm[nv * 3 + k] = n[k]; }
                uv[nv * 2] = t[v][0]; uv[nv * 2 + 1] = t[v][1];
                nv++;
            }
            const uint32_t f[6] = { b, b + 1, b + 2, b, b + 2, b + 3 }, r[6] = { b, b + 2, b + 1, b, b + 3, b + 2 };
            for (int k = 0; k < 6; k++) idx[ni++] = side ? r[k] : f[k];
        }
    };
    for (int c = 0; c < 3; c++) {
        float a = (float)c * 3.14159265f / 3.0f, dx = cosf(a) * r, dz = -sinf(a) * r;
        const float q[4][3] = { { -dx, mn[1], -dz }, { dx, mn[1], dz }, { dx, mx[1], dz }, { -dx, mx[1], -dz } };
        const float t[4][2] = { { 0, sv }, { su, sv }, { su, 0 }, { 0, 0 } };
        card(q, t, false);
    }
    float cy = mn[1] + hgt * 0.55f;                 // the level card through the crown
    {
        const float q[4][3] = { { -r, cy, r }, { r, cy, r }, { r, cy, -r }, { -r, cy, -r } };
        const float t[4][2] = { { 0.5f, tv }, { 1.0f, tv }, { 1.0f, 0 }, { 0.5f, 0 } };
        card(q, t, true);
    }
    mof_wtexture tex;
    mof_wtexture_default(&tex);
    tex.name = "impostor";
    tex.codec = MOF_TEX_PNG;
    tex.width = (uint32_t)pw; tex.height = (uint32_t)ph; tex.mip_count = 1;
    tex.data = png; tex.data_size = png_n;
    mof_wmaterial mat;
    mof_wmaterial_default(&mat);
    mat.name = "impostor";
    mat.alpha_mode = MOF_ALPHA_MASK;
    mat.alpha_cutoff = 0.5f;
    mat.double_sided = 0;
    mat.roughness = 1.0f;
    mat.tex[MOF_SLOT_BASE_COLOR].texture = 0;
    mof_wsubmesh sub = { 0, (uint32_t)ni, 0 };
    mof_wmesh mesh;
    mof_wmesh_default(&mesh);
    mesh.name = "impostor";
    mesh.vertex_count = (uint32_t)nv;
    mesh.positions = pos; mesh.normals = nrm; mesh.uv0 = uv;
    mesh.index_count = (uint32_t)ni; mesh.indices = idx;
    mesh.submeshes = &sub; mesh.submesh_count = 1;
    mof_wnode node;
    mof_wnode_default(&node);
    node.name = "impostor";
    node.mesh = 0;
    mof_wdesc out = *d;
    out.mesh_count = 1; out.meshes = &mesh;
    out.material_count = 1; out.materials = &mat;
    out.texture_count = 1; out.textures = &tex;
    out.node_count = 1; out.nodes = &node;
    out.bone_count = 0; out.bones = nullptr;
    out.extra_chunk_count = 0; out.extra_chunks = nullptr;
    bool ok = write_reduced(&out, 0, path);
    free(png);
    return ok;
}


// ---- leaf card clouds (--cards): dense foliage from film-quality leaves at a few thousand triangles

namespace {

// Eigenvector of the smallest eigenvalue of a symmetric 3 x 3 matrix (Jacobi rotations).
void smallest_axis(double a[3][3], float out[3]) {
    double v[3][3] = { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } };
    for (int it = 0; it < 24; it++) {
        int p = 0, q = 1;
        if (fabs(a[0][2]) > fabs(a[p][q])) { p = 0; q = 2; }
        if (fabs(a[1][2]) > fabs(a[p][q])) { p = 1; q = 2; }
        if (fabs(a[p][q]) < 1e-12) break;
        double th = 0.5 * atan2(2.0 * a[p][q], a[q][q] - a[p][p]);
        double c = cos(th), sn = sin(th);
        for (int k = 0; k < 3; k++) {
            double akp = a[k][p], akq = a[k][q];
            a[k][p] = c * akp - sn * akq;
            a[k][q] = sn * akp + c * akq;
        }
        for (int k = 0; k < 3; k++) {
            double apk = a[p][k], aqk = a[q][k];
            a[p][k] = c * apk - sn * aqk;
            a[q][k] = sn * apk + c * aqk;
        }
        for (int k = 0; k < 3; k++) {
            double vkp = v[k][p], vkq = v[k][q];
            v[k][p] = c * vkp - sn * vkq;
            v[k][q] = sn * vkp + c * vkq;
        }
    }
    int m = 0;
    for (int k = 1; k < 3; k++) if (a[k][k] < a[m][m]) m = k;
    float l = (float)sqrt(v[0][m] * v[0][m] + v[1][m] * v[1][m] + v[2][m] * v[2][m]);
    for (int k = 0; k < 3; k++) out[k] = l > 0 ? (float)v[k][m] / l : (k == 2 ? 1.0f : 0.0f);
}

void cross3(const float* a, const float* b, float* o) { o[0] = a[1] * b[2] - a[2] * b[1]; o[1] = a[2] * b[0] - a[0] * b[2]; o[2] = a[0] * b[1] - a[1] * b[0]; }
void norm3(float* a) { float l = sqrtf(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]); if (l > 0) for (int k = 0; k < 3; k++) a[k] /= l; }

}  // namespace

// Writes `d` with its leaf parts (alpha mask materials) as a card cloud: the leaves are split into cells about
// `cell` wide (grown until there are at most (budget - trunk) / 2 of them), each cell's leaves are drawn into a
// tile of one picture (at most `atlas` pixels a side) on the plane that fits them best, and each cell becomes
// one card with that tile. The other parts (trunk, branches) are reduced to about 12% of the budget.
static bool write_cards(const mof_wdesc* d, uint64_t budget, int atlas, const char* path) {
    std::vector<Tri> tris = gather(d);
    std::vector<const Tri*> leaf;
    uint64_t opaque_tris = 0;
    auto is_card = [&](int m) { return m >= 0 && (uint32_t)m < d->material_count && d->materials[m].alpha_mode == MOF_ALPHA_MASK; };
    for (const Tri& t : tris) { if (is_card(t.mat)) leaf.push_back(&t); else opaque_tris++; }
    if (leaf.empty()) return write_reduced(d, budget, path);
    // The trunk and branches: the meshes without their leaf submeshes, reduced.
    std::vector<mof_wmesh> meshes(d->meshes, d->meshes + d->mesh_count);
    std::vector<std::vector<mof_wsubmesh>> subs(d->mesh_count);
    for (uint32_t i = 0; i < d->mesh_count; i++) {
        const mof_wmesh& m = d->meshes[i];
        mof_wsubmesh whole = { 0, m.index_count, -1 };
        uint32_t ns = m.submesh_count ? m.submesh_count : 1;
        for (uint32_t k = 0; k < ns; k++) {
            const mof_wsubmesh& sm = m.submesh_count ? m.submeshes[k] : whole;
            if (!is_card(sm.material)) subs[i].push_back(sm);
        }
        if (subs[i].empty()) subs[i].push_back(mof_wsubmesh{ 0, 0, -1 });
        meshes[i].submeshes = subs[i].data();
        meshes[i].submesh_count = (uint32_t)subs[i].size();
    }
    mof_wdesc wood = *d;
    wood.meshes = meshes.data();
    uint64_t wood_target = budget / 8 > 150 ? budget / 8 : 150;
    mof_simplified red;
    memset(&red, 0, sizeof red);
    char err[512];
    const mof_wdesc* wd = &wood;
    if (opaque_tris > wood_target) {
        if (!mof_simplify(&wood, (float)((double)wood_target / (double)opaque_tris), &red, err, sizeof err)) {
            fprintf(stderr, "mofconv: simplify: %s\n", err);
            return false;
        }
        wd = &red.desc;
    }
    uint64_t wood_after = mof_desc_triangles(wd);
    size_t max_cards = budget > wood_after ? (size_t)((budget - wood_after) / 2) : 64;
    if (max_cards < 16) max_cards = 16;
    // Cells: grow until there are few enough.
    float mn[3] = { 1e30f, 1e30f, 1e30f }, mx[3] = { -1e30f, -1e30f, -1e30f };
    for (const Tri* t : leaf)
        for (int k = 0; k < 3; k++) for (int c = 0; c < 3; c++) { mn[c] = fminf(mn[c], t->p[k][c]); mx[c] = fmaxf(mx[c], t->p[k][c]); }
    float cell = fmaxf(fmaxf(mx[0] - mn[0], mx[1] - mn[1]), mx[2] - mn[2]) / 200.0f;
    std::vector<std::vector<const Tri*>> cells;
    for (int tries = 0; tries < 40; tries++) {
        std::vector<std::pair<uint64_t, const Tri*>> keyed;
        keyed.reserve(leaf.size());
        for (const Tri* t : leaf) {
            uint64_t key = 0;
            for (int c = 0; c < 3; c++) {
                float cc = (t->p[0][c] + t->p[1][c] + t->p[2][c]) / 3.0f;
                key = key * 4099u + (uint64_t)(int64_t)floorf((cc - mn[c]) / cell);
            }
            keyed.push_back({ key, t });
        }
        std::sort(keyed.begin(), keyed.end(), [](const std::pair<uint64_t, const Tri*>& a, const std::pair<uint64_t, const Tri*>& b) { return a.first < b.first; });
        size_t count = 0;
        for (size_t i = 0; i < keyed.size(); i++) count += i == 0 || keyed[i].first != keyed[i - 1].first;
        if (count <= max_cards || tries == 39) {
            cells.clear();
            for (size_t i = 0; i < keyed.size(); i++) {
                if (i == 0 || keyed[i].first != keyed[i - 1].first) cells.emplace_back();
                cells.back().push_back(keyed[i].second);
            }
            break;
        }
        cell *= 1.15f;
    }
    // Decoded base colour textures for drawing the tiles.
    std::vector<Img> texs(d->texture_count);
    for (uint32_t i = 0; i < d->texture_count; i++) {
        bool used = false;
        for (uint32_t m = 0; m < d->material_count; m++) used |= is_card((int)m) && d->materials[m].tex[MOF_SLOT_BASE_COLOR].texture == (int)i;
        if (!used) continue;
        const mof_wtexture& t = d->textures[i];
        int c = 0;
        if (t.codec == MOF_TEX_RAW_RGBA8) {
            texs[i].w = (int)t.width; texs[i].h = (int)t.height;
            texs[i].px = (uint8_t*)malloc((size_t)t.width * t.height * 4);
            if (texs[i].px) memcpy(texs[i].px, t.data, (size_t)t.width * t.height * 4);
        } else {
            texs[i].px = stbi_load_from_memory(t.data, (int)t.data_size, &texs[i].w, &texs[i].h, &c, 4);
        }
    }
    size_t n = cells.size();
    int cols = (int)ceil(sqrt((double)n));
    int rows = (int)((n + (size_t)cols - 1) / (size_t)cols);
    int tile = atlas / cols;
    if (tile > 64) tile = 64;
    if (tile < 4) tile = 4;
    int aw = cols * tile, ah = rows * tile;
    std::vector<uint8_t> pic((size_t)aw * ah * 4, 0);
    std::vector<float> pos, nrm, uv;
    std::vector<uint32_t> idx;
    for (size_t ci = 0; ci < n; ci++) {
        const std::vector<const Tri*>& cl = cells[ci];
        double wsum = 0, m[3] = { 0, 0, 0 };
        for (const Tri* t : cl)
            for (int k = 0; k < 3; k++) { for (int c = 0; c < 3; c++) m[c] += t->p[k][c]; wsum += 1; }
        float o[3];
        for (int c = 0; c < 3; c++) o[c] = (float)(m[c] / wsum);
        double cov[3][3] = {};
        for (const Tri* t : cl)
            for (int k = 0; k < 3; k++)
                for (int i = 0; i < 3; i++)
                    for (int j = 0; j < 3; j++) cov[i][j] += (double)(t->p[k][i] - o[i]) * (double)(t->p[k][j] - o[j]);
        float nn[3];
        smallest_axis(cov, nn);
        // Cards face outwards from the trunk where they can (lit like the outside of the crown).
        float radial[3] = { o[0], 0, o[2] };
        if (nn[0] * radial[0] + nn[2] * radial[2] < 0) for (int k = 0; k < 3; k++) nn[k] = -nn[k];
        float ref[3] = { 0, 1, 0 };
        if (fabsf(nn[1]) > 0.9f) { ref[0] = 1; ref[1] = 0; }
        float ta[3], tb[3];
        cross3(ref, nn, ta); norm3(ta);
        cross3(nn, ta, tb); norm3(tb);
        Proj pj;
        for (int k = 0; k < 3; k++) { pj.o[k] = o[k]; pj.ax[k] = ta[k]; pj.ay[k] = tb[k]; pj.az[k] = nn[k]; }
        float lo[2] = { 1e30f, 1e30f }, hi[2] = { -1e30f, -1e30f };
        for (const Tri* t : cl)
            for (int k = 0; k < 3; k++) {
                float u = pdot(ta, t->p[k], o), v = pdot(tb, t->p[k], o);
                lo[0] = fminf(lo[0], u); hi[0] = fmaxf(hi[0], u); lo[1] = fminf(lo[1], v); hi[1] = fmaxf(hi[1], v);
            }
        float lim = cell * 0.9f;                    // triangles reaching far out of the cell do not stretch the card
        lo[0] = fmaxf(lo[0], -lim); lo[1] = fmaxf(lo[1], -lim); hi[0] = fminf(hi[0], lim); hi[1] = fminf(hi[1], lim);
        if (hi[0] - lo[0] < 1e-4f || hi[1] - lo[1] < 1e-4f) continue;
        pj.lo[0] = lo[0]; pj.lo[1] = lo[1]; pj.hi[0] = hi[0]; pj.hi[1] = hi[1];
        int tx = (int)(ci % (size_t)cols) * tile, ty = (int)(ci / (size_t)cols) * tile;
        render_view(cl.data(), cl.size(), d, texs, pj, pic.data() + ((size_t)ty * aw + tx) * 4, tile, tile, aw * 4, true);
        // the card: tile uvs inset half a texel
        float u0 = ((float)tx + 0.5f) / (float)aw, u1 = ((float)(tx + tile) - 0.5f) / (float)aw;
        float v0 = ((float)ty + 0.5f) / (float)ah, v1 = ((float)(ty + tile) - 0.5f) / (float)ah;
        uint32_t b = (uint32_t)(pos.size() / 3);
        const float cu[4] = { lo[0], hi[0], hi[0], lo[0] }, cv[4] = { lo[1], lo[1], hi[1], hi[1] };
        const float tu[4] = { u0, u1, u1, u0 }, tv[4] = { v1, v1, v0, v0 };
        for (int k = 0; k < 4; k++) {
            for (int c = 0; c < 3; c++) pos.push_back(o[c] + ta[c] * cu[k] + tb[c] * cv[k]);
            for (int c = 0; c < 3; c++) nrm.push_back(nn[c]);
            uv.push_back(tu[k]); uv.push_back(tv[k]);
        }
        const uint32_t q[6] = { b, b + 1, b + 2, b, b + 2, b + 3 };
        idx.insert(idx.end(), q, q + 6);
    }
    for (Img& t : texs) if (t.px) free(t.px);
    uint8_t* png = nullptr;
    size_t png_n = 0;
    void* ctx[2] = { nullptr, &png_n };
    stbi_write_png_to_func(png_out, ctx, aw, ah, 4, pic.data(), aw * 4);
    png = (uint8_t*)ctx[0];
    if (!png || idx.empty()) { free(png); mof_simplified_free(&red); return write_reduced(d, budget, path); }
    // The model: the reduced wood plus one mesh of cards (its own node at the model's origin).
    std::vector<mof_wmesh> om(wd->meshes, wd->meshes + wd->mesh_count);
    std::vector<mof_wnode> on(wd->nodes, wd->nodes + wd->node_count);
    std::vector<mof_wmaterial> omat(wd->materials, wd->materials + wd->material_count);
    std::vector<mof_wtexture> otex(wd->textures, wd->textures + wd->texture_count);
    mof_wtexture tex;
    mof_wtexture_default(&tex);
    tex.name = "leaf_cards";
    tex.codec = MOF_TEX_PNG;
    tex.width = (uint32_t)aw; tex.height = (uint32_t)ah; tex.mip_count = 1;
    tex.data = png; tex.data_size = png_n;
    otex.push_back(tex);
    mof_wmaterial mat;
    mof_wmaterial_default(&mat);
    mat.name = "leaf_cards";
    mat.alpha_mode = MOF_ALPHA_MASK;
    mat.alpha_cutoff = 0.5f;
    mat.double_sided = 1;
    mat.roughness = 1.0f;
    mat.tex[MOF_SLOT_BASE_COLOR].texture = (int32_t)otex.size() - 1;
    omat.push_back(mat);
    mof_wsubmesh csub = { 0, (uint32_t)idx.size(), (int32_t)omat.size() - 1 };
    mof_wmesh cm;
    mof_wmesh_default(&cm);
    cm.name = "leaf_cards";
    cm.vertex_count = (uint32_t)(pos.size() / 3);
    cm.positions = pos.data(); cm.normals = nrm.data(); cm.uv0 = uv.data();
    cm.index_count = (uint32_t)idx.size(); cm.indices = idx.data();
    cm.submeshes = &csub; cm.submesh_count = 1;
    if (cm.vertex_count > 65535) cm.force_index32 = 1;
    om.push_back(cm);
    mof_wnode cn;
    mof_wnode_default(&cn);
    cn.name = "leaf_cards";
    cn.mesh = (int32_t)om.size() - 1;
    on.push_back(cn);
    mof_wdesc out = *wd;
    out.mesh_count = (uint32_t)om.size(); out.meshes = om.data();
    out.node_count = (uint32_t)on.size(); out.nodes = on.data();
    out.material_count = (uint32_t)omat.size(); out.materials = omat.data();
    out.texture_count = (uint32_t)otex.size(); out.textures = otex.data();
    printf("%s: %zu leaf cards (cells of %.2f m, %d x %d picture) + %llu triangles of wood\n", path, idx.size() / 6, (double)cell, aw, ah,
           (unsigned long long)wood_after);
    bool ok = write_reduced(&out, 0, path);
    free(png);
    mof_simplified_free(&red);
    return ok;
}

int main(int argc, char** argv) {
    const char* pos[2] = {nullptr, nullptr};
    int npos = 0;
    bool info = false;
    uint64_t max_tris = 0;
    uint64_t lods[8];
    int nlods = 0;
    const char* alphas[16];
    int nalpha = 0;
    bool split = false;
    int max_texture = 0;
    int impostor = 0;
    int cards = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--info")) info = true;
        else if (!strcmp(argv[i], "--max-triangles") && i + 1 < argc) max_tris = strtoull(argv[++i], nullptr, 10);
        else if (!strcmp(argv[i], "--split")) split = true;
        else if (!strcmp(argv[i], "--max-texture") && i + 1 < argc) max_texture = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--impostor") && i + 1 < argc) impostor = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--cards") && i + 1 < argc) cards = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--alpha") && i + 1 < argc) { if (nalpha < 16) alphas[nalpha++] = argv[++i]; else ++i; }
        else if (!strcmp(argv[i], "--lods") && i + 1 < argc) {
            for (char* p = argv[++i]; *p && nlods < 8;) {
                lods[nlods++] = strtoull(p, &p, 10);
                while (*p == ',' || *p == ' ') p++;
            }
        }
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) { usage(); return 0; }
        else if (npos < 2) pos[npos++] = argv[i];
        else { usage(); return 2; }
    }
    if (npos == 1 && info && ends_with(pos[0], ".mof")) return show_info_file(pos[0]);
    if (npos != 2) { usage(); return 2; }

    mof_model model;
    char err[512];
    if (!mof_import_file(pos[0], &model, err, sizeof err)) {
        fprintf(stderr, "mofconv: %s\n", err);
        return 1;
    }
    if (model.warnings[0]) fprintf(stderr, "mofconv: warnings:\n%s", model.warnings);
    void* keep[256];
    int nkeep = 0;
    for (int a = 0; a < nalpha; a++) {
        char name[128];
        const char* eq = strchr(alphas[a], '=');
        if (!eq || eq == alphas[a] || (size_t)(eq - alphas[a]) >= sizeof name) { fprintf(stderr, "mofconv: --alpha wants NAME=FILE\n"); return 2; }
        snprintf(name, sizeof name, "%.*s", (int)(eq - alphas[a]), alphas[a]);
        int n = apply_alpha(&model.desc, name, eq + 1, keep, &nkeep);
        if (n < 0) return 1;
        if (n == 0) fprintf(stderr, "mofconv: warning: no material with a base color texture matches '%s'\n", name);
        if (nkeep > 240) break;
    }
    if (max_texture > 0) shrink_textures(&model.desc, max_texture, keep, &nkeep, 250);
    // The files to write: the model, or each root node's mesh (--split).
    size_t n = strlen(pos[1]);
    if (n > 4 && ends_with(pos[1], ".mof")) n -= 4;
    bool ok = true;
    auto write_set = [&](const mof_wdesc* d, const char* base, size_t blen) {
        char path[1024];
        snprintf(path, sizeof path, "%.*s.mof", (int)blen, base);
        // --cards: leaves as card clouds, the picture halving with each LOD
        ok = ok && (cards > 0 && max_tris ? write_cards(d, max_tris, cards, path) : write_reduced(d, max_tris, path));
        for (int l = 0; ok && l < nlods; l++) {
            snprintf(path, sizeof path, "%.*s_lod%d.mof", (int)blen, base, l + 1);
            int pic = cards >> (l + 1);
            ok = cards > 0 ? write_cards(d, lods[l], pic > 64 ? pic : 64, path) : write_reduced(d, lods[l], path);
        }
        if (ok && impostor > 0) {
            snprintf(path, sizeof path, "%.*s_lod%d.mof", (int)blen, base, nlods + 1);
            ok = write_impostor(d, impostor, path);
        }
    };
    bool any_root_mesh = false;
    if (split)
        for (uint32_t i = 0; i < model.desc.node_count; i++) any_root_mesh |= model.desc.nodes[i].parent < 0 && model.desc.nodes[i].mesh >= 0;
    if (!split || model.desc.node_count == 0 || !any_root_mesh) {
        if (split) fprintf(stderr, "mofconv: --split: no root nodes with meshes, writing one file\n");
        write_set(&model.desc, pos[1], n);
    } else {
        int k = 0;
        for (uint32_t i = 0; i < model.desc.node_count && ok; i++) {
            const mof_wnode& nd = model.desc.nodes[i];
            if (nd.parent >= 0 || nd.mesh < 0) continue;
            SplitDesc sd;
            if (!split_node(&model.desc, i, &sd)) continue;
            char base[1024];
            snprintf(base, sizeof base, "%.*s_%d", (int)n, pos[1], k++);
            write_set(&sd.d, base, strlen(base));
        }
    }
    mof_model_free(&model);
    for (int k = 0; k < nkeep; k++) free(keep[k]);
    if (!ok) return 1;
    return info ? show_info_file(pos[1]) : 0;
}
