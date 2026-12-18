// SSRGodRays.cpp
// AML mod untuk GTA SA Android 2.10 (libGTASA.so unprotected, armv7 / arm64)
// Efek: Stochastic Screen-Space Reflections + Screen-Space God Rays
//
// Cara kerja (tanpa offset hardcode):
//  1. GOT-hook di libGTASA.so: glBindFramebuffer(0) dialihkan ke FBO milik kita
//     (color tex + depth tex via GL_OES_depth_texture), dan eglSwapBuffers
//     dicegat untuk menjalankan post-process sebelum frame ditampilkan.
//  2. Pass: SSR (half-res, stochastic) -> bilateral blur -> occlusion/sun detect
//     -> radial god rays -> composite ke framebuffer asli.
//  3. Posisi matahari dideteksi otomatis dari piksel langit yang terang.
#include <mod/amlmod.h>
#include <android/log.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <link.h>
#include <elf.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "SSRGodRays", __VA_ARGS__)

MYMOD(net.local.ssrgodrays, SSR and God Rays, 1.0, local)

// ============================== Config ==============================
static struct {
    float enable = 1, ssr = 1, rays = 1, debug = 0;
    float ssrSteps = 16, ssrStrength = 0.7f, ssrDist = 60, ssrThick = 1.5f;
    float ssrRough = 0.10f, ssrF0 = 0.12f, ssrHoriz = 0.80f;
    float fovDeg = 70, nearZ = 0.9f, farZ = 1000, skyDepth = 0.99999f;
    float rayStrength = 0.7f, rayDensity = 0.95f, rayDecay = 0.96f, rayExposure = 2.5f, rayThresh = 0.75f;
} C;

static const struct { const char* k; float* v; } kTab[] = {
    {"Enable", &C.enable}, {"SSR", &C.ssr}, {"GodRays", &C.rays}, {"Debug", &C.debug},
    {"SSRSteps", &C.ssrSteps}, {"SSRStrength", &C.ssrStrength}, {"SSRMaxDist", &C.ssrDist},
    {"SSRThickness", &C.ssrThick}, {"SSRRoughness", &C.ssrRough}, {"SSRBaseReflect", &C.ssrF0},
    {"SSRHorizontalMin", &C.ssrHoriz},
    {"FovDeg", &C.fovDeg}, {"NearZ", &C.nearZ}, {"FarZ", &C.farZ}, {"SkyDepth", &C.skyDepth},
    {"RayStrength", &C.rayStrength}, {"RayDensity", &C.rayDensity}, {"RayDecay", &C.rayDecay},
    {"RayExposure", &C.rayExposure}, {"RayThreshold", &C.rayThresh},
};

static void CfgPath(char* out, size_t n, bool dirOnly) {
    char pkg[128] = {0};
    if (FILE* f = fopen("/proc/self/cmdline", "r")) { size_t r = fread(pkg, 1, sizeof(pkg) - 1, f); (void)r; fclose(f); }
    snprintf(out, n, "/storage/emulated/0/Android/data/%s/files/configs", pkg);
    if (!dirOnly) { size_t l = strlen(out); snprintf(out + l, n - l, "/SSRGodRays.ini"); }
}

static void LoadCfg() {
    char dir[256], path[300];
    CfgPath(dir, sizeof dir, true);
    CfgPath(path, sizeof path, false);
    FILE* f = fopen(path, "r");
    if (!f) {  // tulis default supaya gampang diedit
        mkdir(dir, 0777);
        if ((f = fopen(path, "w"))) {
            fputs("; SSR + God Rays - edit lalu restart game\n", f);
            for (auto& e : kTab) fprintf(f, "%s = %g\n", e.k, *e.v);
            fclose(f);
        }
        return;
    }
    char line[160];
    while (fgets(line, sizeof line, f)) {
        char* eq = strchr(line, '=');
        if (!eq || line[0] == ';' || line[0] == '#' || line[0] == '[') continue;
        *eq = 0;
        char* k = line;
        while (*k == ' ' || *k == '\t') k++;
        char* e = eq - 1;
        while (e >= k && (*e == ' ' || *e == '\t')) *e-- = 0;
        for (auto& t : kTab) if (!strcmp(t.k, k)) *t.v = (float)atof(eq + 1);
    }
    fclose(f);
}

// ============================== GOT hook ==============================
#if defined(__LP64__)
typedef Elf64_Rela RelT;
#define R_SYM(i) ELF64_R_SYM(i)
#define R_TYP(i) ELF64_R_TYPE(i)
#define IS_GOT_RELOC(t) ((t) == 1025 || (t) == 1026)  // GLOB_DAT / JUMP_SLOT (aarch64)
#else
typedef Elf32_Rel RelT;
#define R_SYM(i) ELF32_R_SYM(i)
#define R_TYP(i) ELF32_R_TYPE(i)
#define IS_GOT_RELOC(t) ((t) == 21 || (t) == 22)      // GLOB_DAT / JUMP_SLOT (arm)
#endif

struct FindMod { const char* name; uintptr_t base; ElfW(Dyn)* dyn; };

static int PhdrCb(struct dl_phdr_info* i, size_t, void* d) {
    FindMod* f = (FindMod*)d;
    if (!i->dlpi_name || !strstr(i->dlpi_name, f->name)) return 0;
    f->base = i->dlpi_addr;
    for (int k = 0; k < i->dlpi_phnum; k++)
        if (i->dlpi_phdr[k].p_type == PT_DYNAMIC) f->dyn = (ElfW(Dyn)*)(i->dlpi_addr + i->dlpi_phdr[k].p_vaddr);
    return f->dyn ? 1 : 0;
}

static bool PatchSlot(uintptr_t* slot, void* repl, void** orig) {
    long ps = sysconf(_SC_PAGESIZE);
    if (mprotect((void*)((uintptr_t)slot & ~(uintptr_t)(ps - 1)), ps, PROT_READ | PROT_WRITE)) return false;
    if (orig && !*orig) *orig = (void*)*slot;
    *slot = (uintptr_t)repl;
    return true;
}

// Ganti import `name` di modul `lib` (GOT patching). Return jumlah slot yang dipatch.
static int HookImport(const char* lib, const char* name, void* repl, void** orig) {
    FindMod f = {lib, 0, nullptr};
    dl_iterate_phdr(PhdrCb, &f);
    if (!f.dyn) return 0;
    uintptr_t base = f.base;
    auto fix = [&](uintptr_t p) { return p < base ? p + base : p; };  // bionic: d_ptr bisa belum direlokasi
    const char* strtab = nullptr; ElfW(Sym)* symtab = nullptr;
    uintptr_t jmprel = 0, pltsz = 0, rel = 0, relsz = 0;
    for (ElfW(Dyn)* d = f.dyn; d->d_tag != DT_NULL; ++d) {
        switch (d->d_tag) {
            case DT_STRTAB: strtab = (const char*)fix(d->d_un.d_ptr); break;
            case DT_SYMTAB: symtab = (ElfW(Sym)*)fix(d->d_un.d_ptr); break;
            case DT_JMPREL: jmprel = fix(d->d_un.d_ptr); break;
            case DT_PLTRELSZ: pltsz = d->d_un.d_val; break;
#if defined(__LP64__)
            case DT_RELA: rel = fix(d->d_un.d_ptr); break;
            case DT_RELASZ: relsz = d->d_un.d_val; break;
#else
            case DT_REL: rel = fix(d->d_un.d_ptr); break;
            case DT_RELSZ: relsz = d->d_un.d_val; break;
#endif
        }
    }
    if (!strtab || !symtab) return 0;
    int n = 0;
    auto scan = [&](uintptr_t tbl, size_t sz) {
        for (size_t k = 0; k < sz / sizeof(RelT); k++) {
            RelT* r = (RelT*)tbl + k;
            if (!IS_GOT_RELOC(R_TYP(r->r_info))) continue;
            uint32_t si = R_SYM(r->r_info);
            if (!si || strcmp(strtab + symtab[si].st_name, name)) continue;
            if (PatchSlot((uintptr_t*)(base + r->r_offset), repl, orig)) n++;
        }
    };
    if (jmprel) scan(jmprel, pltsz);
    if (rel) scan(rel, relsz);
    return n;
}

// ============================== Shaders ==============================
static const char* kVS = R"GLSL(
attribute vec2 aPos; varying vec2 vUV;
void main(){ vUV = aPos * 0.5 + 0.5; gl_Position = vec4(aPos, 0.0, 1.0); }
)GLSL";

static const char* kHead = R"GLSL(
#ifdef GL_FRAGMENT_PRECISION_HIGH
precision highp float;
#else
precision mediump float;
#endif
varying vec2 vUV;
uniform vec2 uNF;
float lin(float d){ float z = d * 2.0 - 1.0; return 2.0 * uNF.x * uNF.y / (uNF.y + uNF.x - z * (uNF.y - uNF.x)); }
)GLSL";

// ---- Stochastic SSR (half-res). Output = (warna*a, a) premultiplied ----
static const char* kSSR = R"GLSL(
uniform sampler2D uColor; uniform sampler2D uDepth;
uniform vec2 uTan; uniform vec2 uTexel;
uniform float uFrame, uDist, uThick, uRough, uStr, uF0, uHoriz, uSky;
float ign(vec2 p){ return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715)))); }
vec3 vpos(vec2 uv, float d){ float z = lin(d); return vec3((uv * 2.0 - 1.0) * uTan * z, z); }
void main(){
  gl_FragColor = vec4(0.0);
  float d0 = texture2D(uDepth, vUV).r;
  if (d0 >= uSky) return;
  vec3 P = vpos(vUV, d0);
  vec2 s = uTexel * 1.5;
  vec2 uR = vUV + vec2(s.x, 0.0), uL = vUV - vec2(s.x, 0.0);
  vec2 uU = vUV + vec2(0.0, s.y), uD = vUV - vec2(0.0, s.y);
  vec3 PR = vpos(uR, texture2D(uDepth, uR).r), PL = vpos(uL, texture2D(uDepth, uL).r);
  vec3 PU = vpos(uU, texture2D(uDepth, uU).r), PD = vpos(uD, texture2D(uDepth, uD).r);
  vec3 dx = abs(PR.z - P.z) < abs(P.z - PL.z) ? PR - P : P - PL;
  vec3 dy = abs(PU.z - P.z) < abs(P.z - PD.z) ? PU - P : P - PD;
  vec3 N = normalize(cross(dy, dx));
  if (dot(N, P) > 0.0) N = -N;
  float horiz = smoothstep(uHoriz - 0.12, uHoriz, N.y);   // permukaan datar (jalan, kap mobil)
  if (horiz < 0.001) return;
  vec3 V = normalize(P);
  float ndv = clamp(dot(-V, N), 0.0, 1.0);
  float fres = uF0 + (1.0 - uF0) * pow(1.0 - ndv, 5.0);
  vec2 fc = gl_FragCoord.xy;
  float n1 = ign(fc + uFrame * 5.588238);
  float n2 = ign(fc.yx + uFrame * 3.7 + 13.0);
  float n3 = ign(fc * 1.7 + uFrame * 1.3 + 29.0);
  vec3 rnd = normalize(vec3(n1, n2, n3) * 2.0 - 1.0 + vec3(0.0001));
  vec3 R = normalize(reflect(V, N) + rnd * uRough);        // stochastic cone
  if (R.z < 0.02 || dot(R, N) < 0.0) return;
  vec2 hitUV = vec2(0.0); float hit = 0.0; vec2 lastUV = vUV; float inb = 0.0;
  for (int i = 0; i < STEPS; i++) {
    float u = (float(i) + n1) / float(STEPS);               // jitter posisi awal ray
    vec3 Q = P + R * (0.1 + uDist * u * u);
    if (Q.z < uNF.x) break;
    vec2 uv = (Q.xy / (Q.z * uTan)) * 0.5 + 0.5;
    if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0) break;
    float dq = texture2D(uDepth, uv).r;
    lastUV = uv; inb = 1.0;
    if (dq < uSky) {
      float diff = Q.z - lin(dq);
      if (diff > 0.0 && diff < uThick + 0.03 * Q.z) { hit = 1.0; hitUV = uv; break; }
    }
  }
  if (hit < 0.5 && inb > 0.5 && texture2D(uDepth, lastUV).r >= uSky) { hit = 1.0; hitUV = lastUV; }  // pantulan langit
  if (hit < 0.5) return;
  vec3 col = texture2D(uColor, hitUV).rgb;
  vec2 e = abs(hitUV * 2.0 - 1.0);
  float edge = 1.0 - smoothstep(0.75, 1.0, max(e.x, e.y));
  float dfade = 1.0 - smoothstep(uDist, uDist * 3.0, P.z);
  float a = clamp(fres * horiz * edge * dfade * uStr, 0.0, 1.0);
  gl_FragColor = vec4(col * a, a);
}
)GLSL";

// ---- Bilateral blur (separable, depth-aware) untuk denoise stochastic ----
static const char* kBlur = R"GLSL(
uniform sampler2D uSrc; uniform sampler2D uDepth; uniform vec2 uDir;
void main(){
  float zc = lin(texture2D(uDepth, vUV).r);
  vec4 acc = texture2D(uSrc, vUV) * 0.3; float ws = 0.3;
  for (int i = 1; i <= 2; i++) {
    float o = float(i) * 1.5;
    float bw = (i == 1) ? 0.2 : 0.1;
    vec2 u1 = vUV + uDir * o, u2 = vUV - uDir * o;
    float w1 = bw * max(0.0, 1.0 - abs(lin(texture2D(uDepth, u1).r) - zc) / (0.06 * zc + 0.2));
    float w2 = bw * max(0.0, 1.0 - abs(lin(texture2D(uDepth, u2).r) - zc) / (0.06 * zc + 0.2));
    acc += texture2D(uSrc, u1) * w1 + texture2D(uSrc, u2) * w2; ws += w1 + w2;
  }
  gl_FragColor = acc / ws;
}
)GLSL";

// ---- Occlusion: hanya piksel LANGIT yang terang (depth ~ far) ----
static const char* kOccl = R"GLSL(
uniform sampler2D uColor; uniform sampler2D uDepth; uniform vec2 uTexel; uniform float uSky, uThresh;
void main(){
  vec3 acc = vec3(0.0);
  for (int i = 0; i < 4; i++) {
    vec2 o = (vec2(mod(float(i), 2.0), floor(float(i) / 2.0)) - 0.5) * uTexel;
    vec2 uv = vUV + o;
    vec3 c = texture2D(uColor, uv).rgb; float d = texture2D(uDepth, uv).r;
    float l = dot(c, vec3(0.299, 0.587, 0.114));
    float b = clamp((l - uThresh) / (1.0 - uThresh), 0.0, 1.0);
    acc += c * b * step(uSky, d);
  }
  gl_FragColor = vec4(acc * 0.25, 1.0);
}
)GLSL";

// ---- Sun detect: downsample 32x18 dari occlusion ----
static const char* kSun = R"GLSL(
uniform sampler2D uOccl; uniform vec2 uStep;
void main(){
  float s = 0.0;
  for (int y = 0; y < 8; y++) for (int x = 0; x < 8; x++) {
    vec3 c = texture2D(uOccl, vUV + (vec2(float(x), float(y)) - 3.5) * uStep).rgb;
    s += max(c.r, max(c.g, c.b));
  }
  s /= 64.0;
  gl_FragColor = vec4(s, s, s, 1.0);
}
)GLSL";

// ---- Radial blur menuju posisi matahari ----
static const char* kRays = R"GLSL(
uniform sampler2D uOccl; uniform vec2 uSun; uniform float uDens, uDecay, uExp;
void main(){
  vec2 delta = (vUV - uSun) * (uDens / float(RSTEPS));
  float j = fract(sin(dot(vUV, vec2(12.9898, 78.233))) * 43758.5453);
  vec2 p = vUV - delta * j; float illum = 1.0; vec3 acc = vec3(0.0);
  for (int i = 0; i < RSTEPS; i++) {
    p -= delta;
    vec2 ok = step(vec2(0.0), p) * step(p, vec2(1.0));
    acc += texture2D(uOccl, p).rgb * (illum * ok.x * ok.y);
    illum *= uDecay;
  }
  gl_FragColor = vec4(acc * (uExp / float(RSTEPS)), 1.0);
}
)GLSL";

// ---- Composite ke framebuffer asli ----
static const char* kComp = R"GLSL(
uniform sampler2D uColor, uSSR, uRays, uDepth; uniform float uSSRon, uRayAmt, uDebug;
void main(){
  vec3 c = texture2D(uColor, vUV).rgb;
  vec4 r = texture2D(uSSR, vUV) * uSSRon;
  vec3 g = texture2D(uRays, vUV).rgb * uRayAmt;
  vec3 o = c * (1.0 - r.a) + r.rgb;
  o = 1.0 - (1.0 - o) * (1.0 - clamp(g, 0.0, 1.0));     // screen blend
  if (uDebug > 0.5) {
    if (uDebug < 1.5) o = vec3(r.a);                    // 1: mask SSR
    else if (uDebug < 2.5) o = g;                       // 2: god rays saja
    else o = vec3(fract(lin(texture2D(uDepth, vUV).r) * 0.1));  // 3: depth (pita tiap 10 unit)
  }
  gl_FragColor = vec4(o, 1.0);
}
)GLSL";

// ============================== GL resources ==============================
struct RT { GLuint tex = 0, fbo = 0; int w = 0, h = 0; };

static struct {
    EGLContext ctx = EGL_NO_CONTEXT;
    int W = 0, H = 0, hw = 0, hh = 0;
    bool dead = false, ok = false, sceneValid = false;
    GLuint vbo = 0, sceneTex = 0, depthTex = 0, sceneFBO = 0;
    RT T[4], sun;
    GLuint pSSR = 0, pBlur = 0, pOccl = 0, pSun = 0, pRays = 0, pComp = 0;
    unsigned frame = 0;
    float sunUV[2] = {0.5f, 0.7f}, sunTgt[2] = {0.5f, 0.7f}, sunVis = 0, visTgt = 0;
} G;

static void (*o_bindFB)(GLenum, GLuint) = nullptr;
static void (*o_bindFBOES)(GLenum, GLuint) = nullptr;
static EGLBoolean (*o_swap)(EGLDisplay, EGLSurface) = nullptr;

// Simpan/pulihkan state GL milik game supaya cache state game tidak rusak
struct GLSave {
    GLint prog, fb, arr, atex, tex[4], vp[4], aEn[8], a0Size, a0Type, a0Norm, a0Stride, a0Buf;
    void* a0Ptr;
    GLboolean blend, depth, cull, scissor, stencil, cmask[4], dmask;
    void save() {
        glGetIntegerv(GL_CURRENT_PROGRAM, &prog);
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fb);
        glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &arr);
        glGetIntegerv(GL_ACTIVE_TEXTURE, &atex);
        for (int u = 0; u < 4; u++) { glActiveTexture(GL_TEXTURE0 + u); glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex[u]); }
        glActiveTexture(atex);
        glGetIntegerv(GL_VIEWPORT, vp);
        for (int i = 0; i < 8; i++) glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &aEn[i]);
        glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_SIZE, &a0Size);
        glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_TYPE, &a0Type);
        glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_NORMALIZED, &a0Norm);
        glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_STRIDE, &a0Stride);
        glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &a0Buf);
        glGetVertexAttribPointerv(0, GL_VERTEX_ATTRIB_ARRAY_POINTER, &a0Ptr);
        blend = glIsEnabled(GL_BLEND); depth = glIsEnabled(GL_DEPTH_TEST); cull = glIsEnabled(GL_CULL_FACE);
        scissor = glIsEnabled(GL_SCISSOR_TEST); stencil = glIsEnabled(GL_STENCIL_TEST);
        glGetBooleanv(GL_COLOR_WRITEMASK, cmask); glGetBooleanv(GL_DEPTH_WRITEMASK, &dmask);
    }
    void restore() {
        glBindBuffer(GL_ARRAY_BUFFER, a0Buf);
        glVertexAttribPointer(0, a0Size, (GLenum)a0Type, (GLboolean)a0Norm, a0Stride, a0Ptr);
        glBindBuffer(GL_ARRAY_BUFFER, arr);
        for (int i = 0; i < 8; i++) { if (aEn[i]) glEnableVertexAttribArray(i); else glDisableVertexAttribArray(i); }
        for (int u = 0; u < 4; u++) { glActiveTexture(GL_TEXTURE0 + u); glBindTexture(GL_TEXTURE_2D, tex[u]); }
        glActiveTexture(atex);
        glUseProgram(prog);
        glBindFramebuffer(GL_FRAMEBUFFER, fb);
        glViewport(vp[0], vp[1], vp[2], vp[3]);
        (blend ? glEnable : glDisable)(GL_BLEND); (depth ? glEnable : glDisable)(GL_DEPTH_TEST);
        (cull ? glEnable : glDisable)(GL_CULL_FACE); (scissor ? glEnable : glDisable)(GL_SCISSOR_TEST);
        (stencil ? glEnable : glDisable)(GL_STENCIL_TEST);
        glColorMask(cmask[0], cmask[1], cmask[2], cmask[3]); glDepthMask(dmask);
    }
};

static GLuint MakeTex(int w, int h, GLenum fmt, GLenum type, GLint filter) {
    GLuint t; glGenTextures(1, &t); glBindTexture(GL_TEXTURE_2D, t);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, (GLint)fmt, w, h, 0, fmt, type, nullptr);
    return t;
}

static bool MakeRT(RT& r, int w, int h) {
    r.w = w; r.h = h;
    r.tex = MakeTex(w, h, GL_RGBA, GL_UNSIGNED_BYTE, GL_LINEAR);
    glGenFramebuffers(1, &r.fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, r.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, r.tex, 0);
    return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
}

static void FreeRT(RT& r) {
    if (r.fbo) glDeleteFramebuffers(1, &r.fbo);
    if (r.tex) glDeleteTextures(1, &r.tex);
    r = RT();
}

static void FreeTargets() {
    for (auto& r : G.T) FreeRT(r);
    FreeRT(G.sun);
    if (G.sceneFBO) glDeleteFramebuffers(1, &G.sceneFBO);
    if (G.sceneTex) glDeleteTextures(1, &G.sceneTex);
    if (G.depthTex) glDeleteTextures(1, &G.depthTex);
    G.sceneFBO = G.sceneTex = G.depthTex = 0;
}

static bool BuildTargets(int w, int h) {
    FreeTargets();
    G.W = w; G.H = h; G.hw = (w + 1) / 2; G.hh = (h + 1) / 2;
    G.sceneTex = MakeTex(w, h, GL_RGBA, GL_UNSIGNED_BYTE, GL_LINEAR);
    glGenFramebuffers(1, &G.sceneFBO);
    glBindFramebuffer(GL_FRAMEBUFFER, G.sceneFBO);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, G.sceneTex, 0);
    const GLenum types[2] = {GL_UNSIGNED_INT, GL_UNSIGNED_SHORT};
    bool ok = false;
    for (int i = 0; i < 2 && !ok; i++) {
        if (G.depthTex) glDeleteTextures(1, &G.depthTex);
        G.depthTex = MakeTex(w, h, GL_DEPTH_COMPONENT, types[i], GL_NEAREST);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, G.depthTex, 0);
        ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    }
    if (!ok) { LOG("FBO scene + depth texture tidak complete (GL_OES_depth_texture?)"); return false; }
    for (int i = 0; i < 4; i++) if (!MakeRT(G.T[i], G.hw, G.hh)) return false;
    return MakeRT(G.sun, 32, 18);
}

static GLuint Compile(GLenum type, const char** src, int n) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, n, src, nullptr);
    glCompileShader(s);
    GLint ok = 0; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) { char log[512]; glGetShaderInfoLog(s, sizeof log, nullptr, log); LOG("shader error: %s", log); glDeleteShader(s); return 0; }
    return s;
}

static GLuint MakeProg(const char* body, const char* defs) {
    const char* vs[1] = {kVS};
    const char* fs[3] = {kHead, defs, body};
    GLuint v = Compile(GL_VERTEX_SHADER, vs, 1), f = Compile(GL_FRAGMENT_SHADER, fs, 3);
    if (!v || !f) return 0;
    GLuint p = glCreateProgram();
    glAttachShader(p, v); glAttachShader(p, f);
    glBindAttribLocation(p, 0, "aPos");
    glLinkProgram(p);
    GLint ok = 0; glGetProgramiv(p, GL_LINK_STATUS, &ok);
    glDeleteShader(v); glDeleteShader(f);
    if (!ok) { LOG("link program gagal"); return 0; }
    return p;
}

static bool BuildPrograms() {
    char dS[48];
    snprintf(dS, sizeof dS, "#define STEPS %d\n", (int)fminf(fmaxf(C.ssrSteps, 6.f), 48.f));
    G.pSSR = MakeProg(kSSR, dS);
    G.pBlur = MakeProg(kBlur, "");
    G.pOccl = MakeProg(kOccl, "");
    G.pSun = MakeProg(kSun, "");
    G.pRays = MakeProg(kRays, "#define RSTEPS 24\n");
    G.pComp = MakeProg(kComp, "");
    if (!G.pSSR || !G.pBlur || !G.pOccl || !G.pSun || !G.pRays || !G.pComp) return false;
    static const float tri[6] = {-1.f, -1.f, 3.f, -1.f, -1.f, 3.f};
    glGenBuffers(1, &G.vbo);
    glBindBuffer(GL_ARRAY_BUFFER, G.vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof tri, tri, GL_STATIC_DRAW);
    return true;
}

static void ResetIds() {  // context lama sudah mati: jangan glDelete, cukup lupakan
    G.ok = false; G.sceneValid = false;
    G.vbo = G.sceneTex = G.depthTex = G.sceneFBO = 0;
    for (auto& r : G.T) r = RT();
    G.sun = RT();
    G.pSSR = G.pBlur = G.pOccl = G.pSun = G.pRays = G.pComp = 0;
}

static bool Active() { return C.enable > 0.5f && !G.dead; }

static bool EnsureInit() {
    if (G.dead) return false;
    EGLContext ctx = eglGetCurrentContext();
    if (ctx == EGL_NO_CONTEXT) return false;
    EGLDisplay d = eglGetCurrentDisplay();
    EGLSurface s = eglGetCurrentSurface(EGL_DRAW);
    EGLint w = 0, h = 0;
    eglQuerySurface(d, s, EGL_WIDTH, &w);
    eglQuerySurface(d, s, EGL_HEIGHT, &h);
    if (w <= 0 || h <= 0) return false;
    if (G.ok && ctx == G.ctx && w == G.W && h == G.H) return true;

    GLSave st; st.save();
    while (glGetError() != GL_NO_ERROR) {}
    if (ctx != G.ctx) {
        ResetIds(); G.ctx = ctx;
        if (!BuildPrograms()) { G.dead = true; st.restore(); return false; }
    }
    G.ok = BuildTargets(w, h);
    if (!G.ok) { G.dead = true; LOG("init gagal, plugin dimatikan"); }
    else LOG("init OK %dx%d (half %dx%d)", G.W, G.H, G.hw, G.hh);
    st.restore();
    return G.ok;
}

// ============================== Rendering ==============================
#define U1(p, n, v) glUniform1f(glGetUniformLocation(p, n), (v))
#define U2(p, n, a, b) glUniform2f(glGetUniformLocation(p, n), (a), (b))
#define UT(p, n, u) glUniform1i(glGetUniformLocation(p, n), (u))

static void Pass(GLuint prog, GLuint fbo, int w, int h) {
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glViewport(0, 0, w, h);
    glUseProgram(prog);
    U2(prog, "uNF", C.nearZ, C.farZ);
}
static void Tex(int unit, GLuint t) { glActiveTexture(GL_TEXTURE0 + unit); glBindTexture(GL_TEXTURE_2D, t); }
static void Draw() { glDrawArrays(GL_TRIANGLES, 0, 3); }

static void UpdateSun(const uint8_t* px) {
    float sw = 0, sx = 0, sy = 0;
    for (int y = 0; y < 18; y++) for (int x = 0; x < 32; x++) {
        float w = px[(y * 32 + x) * 4] / 255.f; w *= w;
        sw += w; sx += w * (x + 0.5f) / 32.f; sy += w * (y + 0.5f) / 18.f;
    }
    if (sw > 0.15f) { G.sunTgt[0] = sx / sw; G.sunTgt[1] = sy / sw; G.visTgt = fminf(1.f, sw); }
    else G.visTgt = 0;
}

static void PostProcess() {
    if (!G.sceneValid || !G.ok) return;
    GLSave st; st.save();
    glDisable(GL_BLEND); glDisable(GL_DEPTH_TEST); glDisable(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST); glDisable(GL_STENCIL_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glBindBuffer(GL_ARRAY_BUFFER, G.vbo);
    for (int i = 1; i < 8; i++) glDisableVertexAttribArray(i);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);

    const int W = G.W, H = G.H, hw = G.hw, hh = G.hh;
    const bool doSSR = C.ssr > 0.5f, doRays = C.rays > 0.5f;

    // ---- SSR ----
    if (doSSR) {
        float tx = tanf(C.fovDeg * 0.5f * (float)M_PI / 180.f), ty = tx * (float)H / (float)W;
        GLuint p = G.pSSR;
        Pass(p, G.T[0].fbo, hw, hh);
        Tex(0, G.sceneTex); Tex(1, G.depthTex);
        UT(p, "uColor", 0); UT(p, "uDepth", 1);
        U2(p, "uTan", tx, ty); U2(p, "uTexel", 1.f / W, 1.f / H);
        U1(p, "uFrame", (float)(G.frame & 63)); U1(p, "uDist", C.ssrDist); U1(p, "uThick", C.ssrThick);
        U1(p, "uRough", C.ssrRough); U1(p, "uStr", C.ssrStrength); U1(p, "uF0", C.ssrF0);
        U1(p, "uHoriz", C.ssrHoriz); U1(p, "uSky", C.skyDepth);
        Draw();

        p = G.pBlur;                                   // T0 -> T1 (horizontal) -> T0 (vertical)
        Pass(p, G.T[1].fbo, hw, hh);
        Tex(0, G.T[0].tex); Tex(1, G.depthTex); UT(p, "uSrc", 0); UT(p, "uDepth", 1);
        U2(p, "uDir", 1.f / hw, 0.f); Draw();
        Pass(p, G.T[0].fbo, hw, hh);
        Tex(0, G.T[1].tex); Tex(1, G.depthTex); UT(p, "uSrc", 0); UT(p, "uDepth", 1);
        U2(p, "uDir", 0.f, 1.f / hh); Draw();
    }

    // ---- God rays ----
    const bool detect = (G.frame % 6) == 0;
    if (doRays && (detect || G.sunVis > 0.01f)) {
        GLuint p = G.pOccl;
        Pass(p, G.T[2].fbo, hw, hh);
        Tex(0, G.sceneTex); Tex(1, G.depthTex); UT(p, "uColor", 0); UT(p, "uDepth", 1);
        U2(p, "uTexel", 1.f / W, 1.f / H); U1(p, "uSky", C.skyDepth); U1(p, "uThresh", C.rayThresh);
        Draw();
        if (detect) {
            p = G.pSun;
            Pass(p, G.sun.fbo, 32, 18);
            Tex(0, G.T[2].tex); UT(p, "uOccl", 0); U2(p, "uStep", 1.f / (32 * 8), 1.f / (18 * 8));
            Draw();
            uint8_t px[32 * 18 * 4];
            glReadPixels(0, 0, 32, 18, GL_RGBA, GL_UNSIGNED_BYTE, px);
            UpdateSun(px);
        }
    }
    G.sunVis += (G.visTgt - G.sunVis) * 0.15f;
    G.sunUV[0] += (G.sunTgt[0] - G.sunUV[0]) * 0.25f;
    G.sunUV[1] += (G.sunTgt[1] - G.sunUV[1]) * 0.25f;
    if (doRays && G.sunVis > 0.01f) {
        GLuint p = G.pRays;
        Pass(p, G.T[3].fbo, hw, hh);
        Tex(0, G.T[2].tex); UT(p, "uOccl", 0);
        U2(p, "uSun", G.sunUV[0], G.sunUV[1]);
        U1(p, "uDens", C.rayDensity); U1(p, "uDecay", C.rayDecay); U1(p, "uExp", C.rayExposure);
        Draw();
    }

    // ---- Composite -> framebuffer asli ----
    GLuint p = G.pComp;
    Pass(p, 0, W, H);
    Tex(0, G.sceneTex); Tex(1, G.T[0].tex); Tex(2, G.T[3].tex); Tex(3, G.depthTex);
    UT(p, "uColor", 0); UT(p, "uSSR", 1); UT(p, "uRays", 2); UT(p, "uDepth", 3);
    U1(p, "uSSRon", doSSR ? 1.f : 0.f);
    U1(p, "uRayAmt", (doRays && G.sunVis > 0.01f) ? C.rayStrength * G.sunVis : 0.f);
    U1(p, "uDebug", C.debug);
    Draw();

    G.frame++;
    st.restore();
}

// ============================== Hooks ==============================
static void h_bindFB(GLenum t, GLuint fb) {
    if (fb == 0 && t == GL_FRAMEBUFFER && Active() && EnsureInit()) { fb = G.sceneFBO; G.sceneValid = true; }
    o_bindFB(t, fb);
}
static void h_bindFBOES(GLenum t, GLuint fb) {
    if (fb == 0 && t == GL_FRAMEBUFFER && Active() && EnsureInit()) { fb = G.sceneFBO; G.sceneValid = true; }
    o_bindFBOES(t, fb);
}
static EGLBoolean h_swap(EGLDisplay d, EGLSurface s) {
    if (Active()) { EnsureInit(); PostProcess(); }
    EGLBoolean r = o_swap(d, s);
    if (Active() && G.ok && eglGetCurrentContext() == G.ctx) {
        glBindFramebuffer(GL_FRAMEBUFFER, G.sceneFBO);   // frame berikutnya selalu masuk FBO kita
        G.sceneValid = true;
    }
    return r;
}

extern "C" __attribute__((visibility("default"))) void OnModLoad() {
    LoadCfg();
    if (C.enable < 0.5f) { LOG("Enable=0, plugin tidak aktif"); return; }
    int a = HookImport("libGTASA.so", "eglSwapBuffers", (void*)h_swap, (void**)&o_swap);
    int b = HookImport("libGTASA.so", "glBindFramebuffer", (void*)h_bindFB, (void**)&o_bindFB);
    int c = HookImport("libGTASA.so", "glBindFramebufferOES", (void*)h_bindFBOES, (void**)&o_bindFBOES);
    LOG("hook eglSwapBuffers=%d glBindFramebuffer=%d glBindFramebufferOES=%d", a, b, c);
    if (!a || (!b && !c)) {
        G.dead = true;  // hook tidak lengkap -> jangan alihkan framebuffer sama sekali
        LOG("hook gagal: import tidak ditemukan di libGTASA.so, plugin dimatikan");
    }
}
