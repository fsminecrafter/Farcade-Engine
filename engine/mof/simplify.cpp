#include "mof/simplify.h"
#include "meshoptimizer/meshoptimizer.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {

void* keep(mof_simplified* s, size_t bytes) {
    void* p = calloc(1, bytes ? bytes : 1);
    if (!p) return nullptr;
    if (s->block_count == s->block_cap) {
        size_t nc = s->block_cap ? s->block_cap * 2 : 32;
        void** nb = (void**)realloc(s->blocks, nc * sizeof(void*));
        if (!nb) { free(p); return nullptr; }
        s->blocks = nb;
        s->block_cap = nc;
    }
    s->blocks[s->block_count++] = p;
    return p;
}

template <typename T> T* copy_remapped(mof_simplified* s, const T* src, uint32_t comps, const uint32_t* old_of, uint32_t n) {
    if (!src) return nullptr;
    T* d = (T*)keep(s, sizeof(T) * comps * n);
    if (!d) return nullptr;
    for (uint32_t i = 0; i < n; i++) memcpy(d + (size_t)i * comps, src + (size_t)old_of[i] * comps, sizeof(T) * comps);
    return d;
}

uint32_t find_root(uint32_t* par, uint32_t x) {
    while (par[x] != x) { par[x] = par[par[x]]; x = par[x]; }
    return x;
}

uint32_t hash_u32(uint32_t x) {
    x ^= x >> 16; x *= 0x7feb352dU; x ^= x >> 15; x *= 0x846ca68bU; x ^= x >> 16;
    return x;
}

// Leaf and needle cards (an alpha cut-out submesh): whole cards are kept or dropped, never collapsed, so a
// kept card keeps its shape. The cards (pieces joined by shared vertices) are taken in a fixed random order
// until about `target` triangles; each kept card grows about its centre by sqrt(1 / kept share) (at most
// `max_grow`) so the foliage covers about as much as before. Writes the kept indices to `out` and moves the
// kept vertices in `pos` (the mesh's own copy). Returns the indices written.
size_t thin_cards(uint32_t* out, const uint32_t* idx, size_t count, float* pos, uint32_t vertex_count, size_t target, float max_grow) {
    uint32_t* par = (uint32_t*)malloc(sizeof(uint32_t) * vertex_count);
    if (!par) return 0;
    for (uint32_t v = 0; v < vertex_count; v++) par[v] = v;
    for (size_t t = 0; t + 2 < count; t += 3) {
        uint32_t a = find_root(par, idx[t]), b = find_root(par, idx[t + 1]), c = find_root(par, idx[t + 2]);
        par[b] = a;
        par[find_root(par, c)] = a;
    }
    // Keep a card when its root's hash is under the threshold that gives about `target` triangles.
    size_t tris = count / 3;
    double keep = tris ? (double)(target / 3) / (double)tris : 1.0;
    if (keep > 1.0) keep = 1.0;
    uint32_t limit = (uint32_t)(keep * 4294967295.0);
    size_t n = 0;
    for (size_t t = 0; t + 2 < count; t += 3) {
        uint32_t r = find_root(par, idx[t]);
        if (hash_u32(r * 2654435761U + 0x9E37U) > limit) continue;
        out[n++] = idx[t]; out[n++] = idx[t + 1]; out[n++] = idx[t + 2];
    }
    if (n == 0 && count >= 3) { memcpy(out, idx, 3 * sizeof(uint32_t)); n = 3; }
    // Grow the kept cards about their centres.
    double got = (double)(n / 3) / (double)(tris ? tris : 1);
    float grow = got > 0 ? (float)(1.0 / __builtin_sqrt(got)) : 1.0f;
    if (grow > max_grow) grow = max_grow;
    if (grow > 1.001f) {
        float* sum = (float*)calloc((size_t)vertex_count, sizeof(float) * 4);     // per root: x, y, z, count
        uint8_t* moved = (uint8_t*)calloc(vertex_count, 1);
        if (sum && moved) {
            for (size_t i = 0; i < n; i++) {
                uint32_t v = out[i];
                if (moved[v]) continue;
                moved[v] = 1;
                float* c = sum + (size_t)find_root(par, v) * 4;
                c[0] += pos[v * 3]; c[1] += pos[v * 3 + 1]; c[2] += pos[v * 3 + 2]; c[3] += 1.0f;
            }
            memset(moved, 0, vertex_count);
            for (size_t i = 0; i < n; i++) {
                uint32_t v = out[i];
                if (moved[v]) continue;
                moved[v] = 1;
                const float* c = sum + (size_t)find_root(par, v) * 4;
                for (int k = 0; k < 3; k++) {
                    float m = c[k] / c[3];
                    pos[v * 3 + k] = m + (pos[v * 3 + k] - m) * grow;
                }
            }
        }
        free(sum);
        free(moved);
    }
    free(par);
    return n;
}

}  // namespace

uint64_t mof_desc_triangles(const mof_wdesc* d) {
    uint64_t t = 0;
    for (uint32_t m = 0; m < d->mesh_count; m++) t += d->meshes[m].index_count / 3;
    return t;
}

void mof_simplified_free(mof_simplified* s) {
    for (size_t i = 0; i < s->block_count; i++) free(s->blocks[i]);
    free(s->blocks);
    memset(s, 0, sizeof *s);
}

bool mof_simplify(const mof_wdesc* in, float ratio, mof_simplified* out, char* err, size_t errlen) {
    memset(out, 0, sizeof *out);
    out->desc = *in;
    if (!(ratio > 0.0f)) ratio = 0.0001f;
    if (ratio > 1.0f) ratio = 1.0f;
    out->triangles_before = mof_desc_triangles(in);
    mof_wmesh* meshes = (mof_wmesh*)keep(out, sizeof(mof_wmesh) * (in->mesh_count ? in->mesh_count : 1));
    if (!meshes) { snprintf(err, errlen, "out of memory"); return false; }
    for (uint32_t mi = 0; mi < in->mesh_count; mi++) {
        const mof_wmesh& src = in->meshes[mi];
        mof_wmesh& dst = meshes[mi];
        dst = src;
        if (!src.indices || src.index_count < 3 || ratio >= 1.0f) continue;
        mof_wsubmesh whole = { 0, src.index_count, -1 };
        const mof_wsubmesh* subs = src.submesh_count ? src.submeshes : &whole;
        uint32_t nsub = src.submesh_count ? src.submesh_count : 1;
        uint32_t* idx = (uint32_t*)keep(out, sizeof(uint32_t) * src.index_count);
        mof_wsubmesh* nsubs = (mof_wsubmesh*)keep(out, sizeof(mof_wsubmesh) * nsub);
        if (!idx || !nsubs) { snprintf(err, errlen, "out of memory"); return false; }
        uint32_t at = 0;
        float* moved_pos = nullptr;                 // the mesh's positions, once a card submesh moves its cards
        for (uint32_t si = 0; si < nsub; si++) {
            const mof_wsubmesh& sm = subs[si];
            const uint32_t* sidx = src.indices + sm.first_index;
            size_t count = sm.index_count / 3 * 3;
            size_t target = (size_t)((double)count * ratio / 3.0 + 0.5) * 3;
            if (target < 3) target = 3;
            size_t got = count;
            const bool cards = sm.material >= 0 && (uint32_t)sm.material < in->material_count &&
                               in->materials[sm.material].alpha_mode == MOF_ALPHA_MASK;
            if (target < count && cards) {
                if (!moved_pos) {
                    moved_pos = (float*)keep(out, sizeof(float) * 3 * src.vertex_count);
                    if (!moved_pos) { snprintf(err, errlen, "out of memory"); return false; }
                    memcpy(moved_pos, src.positions, sizeof(float) * 3 * src.vertex_count);
                }
                got = thin_cards(idx + at, sidx, count, moved_pos, src.vertex_count, target, 8.0f);
            } else if (target < count) {
                float e = 0;
                got = meshopt_simplify(idx + at, sidx, count, src.positions, src.vertex_count, 12, target, 0.05f, 0, &e);
                // Separate small pieces cannot be collapsed into each other: merge nearby geometry instead.
                if (got > target + target / 3)
                    got = meshopt_simplifySloppy(idx + at, sidx, count, src.positions, src.vertex_count, 12, target, 1.0f, &e);
                if (got == 0 && count >= 3) {   // everything merged away: keep the largest pieces' first triangle
                    memcpy(idx + at, sidx, 3 * sizeof(uint32_t));
                    got = 3;
                }
            } else {
                memcpy(idx + at, sidx, count * sizeof(uint32_t));
            }
            nsubs[si] = sm;
            nsubs[si].first_index = at;
            nsubs[si].index_count = (uint32_t)got;
            at += (uint32_t)got;
        }
        // Compact the vertices still used.
        uint32_t* new_of = (uint32_t*)malloc(sizeof(uint32_t) * src.vertex_count);
        uint32_t* old_of = (uint32_t*)malloc(sizeof(uint32_t) * src.vertex_count);
        if (!new_of || !old_of) { free(new_of); free(old_of); snprintf(err, errlen, "out of memory"); return false; }
        memset(new_of, 0xFF, sizeof(uint32_t) * src.vertex_count);
        uint32_t nv = 0;
        for (uint32_t i = 0; i < at; i++) {
            uint32_t v = idx[i];
            if (new_of[v] == 0xFFFFFFFFu) { new_of[v] = nv; old_of[nv++] = v; }
            idx[i] = new_of[v];
        }
        dst.vertex_count = nv;
        dst.positions = copy_remapped(out, moved_pos ? moved_pos : src.positions, 3, old_of, nv);
        dst.normals = copy_remapped(out, src.normals, 3, old_of, nv);
        dst.tangents = copy_remapped(out, src.tangents, 4, old_of, nv);
        dst.uv0 = copy_remapped(out, src.uv0, 2, old_of, nv);
        dst.uv1 = copy_remapped(out, src.uv1, 2, old_of, nv);
        dst.colors = copy_remapped(out, src.colors, 4, old_of, nv);
        dst.joints = copy_remapped(out, src.joints, 4, old_of, nv);
        dst.weights_f32 = copy_remapped(out, src.weights_f32, 4, old_of, nv);
        dst.weights_u16 = copy_remapped(out, src.weights_u16, 4, old_of, nv);
        free(new_of);
        free(old_of);
        if (nv && !dst.positions) { snprintf(err, errlen, "out of memory"); return false; }
        dst.indices = idx;
        dst.index_count = at;
        dst.submeshes = nsubs;
        dst.submesh_count = nsub;
    }
    out->desc.meshes = meshes;
    out->triangles_after = mof_desc_triangles(&out->desc);
    return true;
}
