/* SPDX-License-Identifier: MPL-2.0 */
/* DXC through its COM interfaces (dxcapi.h). They are declared here by hand because that header is C++. */
#include "dxc.h"

#include "program.h"

#include <SDL3/SDL.h>
#include <wchar.h>

#ifdef _WIN32
#define COM __stdcall
#define DXC_LIBRARY "dxcompiler.dll"
#else
#define COM
#define DXC_LIBRARY "libdxcompiler.so"
#endif
#define STACK_BYTES (64 << 20) /* address space; only what is used takes memory */

typedef struct guid { Uint32 a; Uint16 b, c; Uint8 d[8]; } guid;
static const guid k_clsid_compiler = {0x73e22d93, 0xe6ce, 0x47f3, {0xb5, 0xbf, 0xf0, 0x66, 0x4f, 0x39, 0xc1, 0xb0}};
static const guid k_iid_compiler3 = {0x228b4687, 0x5a6a, 0x4730, {0x90, 0x0c, 0x97, 0x02, 0xb2, 0x20, 0x3f, 0x54}};
static const guid k_iid_result = {0xcedb484a, 0xd4e9, 0x445a, {0xb9, 0x91, 0xca, 0x21, 0xca, 0x15, 0x7d, 0xc2}};

/* Each table lists the methods of its interface in order, up to the last one called; HRESULT is Sint32, below 0 on
 * failure. */
#define UNKNOWN(T)                                   \
    Sint32(COM* query)(T*, const guid*, void**);     \
    unsigned long(COM* add_ref)(T*);                 \
    unsigned long(COM* release)(T*)
typedef struct blob blob;
struct blob {
    const struct {
        UNKNOWN(blob);
        void*(COM* data)(blob*);
        size_t(COM* size)(blob*);
    }* v;
};
typedef struct result result; /* IDxcOperationResult */
struct result {
    const struct {
        UNKNOWN(result);
        Sint32(COM* status)(result*, Sint32*);
        Sint32(COM* object)(result*, blob**);
        Sint32(COM* errors)(result*, blob**);
    }* v;
};
typedef struct source { const void* data; size_t size; Uint32 encoding; } source; /* DxcBuffer */
typedef struct compiler compiler; /* IDxcCompiler3 */
struct compiler {
    const struct {
        UNKNOWN(compiler);
        Sint32(COM* compile)(compiler*, const source*, const wchar_t**, Uint32, void*, const guid*, void**);
    }* v;
};
typedef Sint32(COM* create_fn)(const guid*, const guid*, void**);

struct brr_dxc {
    SDL_SharedObject* lib;
    compiler* c;
};

brr_dxc* brr_dxc_open(void)
{
    const char* base = SDL_GetBasePath();
    char* path = NULL;
    brr_dxc* d = SDL_calloc(1, sizeof *d);
    if (!base || !d || SDL_asprintf(&path, "%s" DXC_LIBRARY, base) < 0) {
        SDL_free(d);
        return NULL;
    }
    d->lib = SDL_LoadObject(path);
    SDL_free(path);
    const create_fn create = d->lib ? (create_fn)SDL_LoadFunction(d->lib, "DxcCreateInstance") : NULL;
    if (create && create(&k_clsid_compiler, &k_iid_compiler3, (void**)&d->c) >= 0 && d->c)
        return d;
    if (create)
        SDL_SetError("%s has no IDxcCompiler3", DXC_LIBRARY);
    d->c = NULL;
    brr_dxc_close(d);
    return NULL;
}

void brr_dxc_close(brr_dxc* d)
{
    if (!d)
        return;
    if (d->c)
        d->c->v->release(d->c);
    if (d->lib)
        SDL_UnloadObject(d->lib);
    SDL_free(d);
}

typedef struct job {
    compiler* c;
    const source* src;
    const wchar_t** args;
    Uint32 nargs;
    result* r;
    Sint32 hr;
} job;

static int SDLCALL run_job(void* user)
{
    job* j = user;
    j->hr = j->c->v->compile(j->c, j->src, j->args, j->nargs, NULL, &k_iid_result, (void**)&j->r);
    return 0;
}

/* DXC recurses along chains of instructions, and a program of BRR_HLSL_MAX_INS can overflow a default stack of 1 MiB,
 * which would end the process. */
static int run_with_stack(job* j)
{
    const SDL_PropertiesID p = SDL_CreateProperties();
    const int set = SDL_SetPointerProperty(p, SDL_PROP_THREAD_CREATE_ENTRY_FUNCTION_POINTER, (void*)run_job) &&
                    SDL_SetPointerProperty(p, SDL_PROP_THREAD_CREATE_USERDATA_POINTER, j) &&
                    SDL_SetStringProperty(p, SDL_PROP_THREAD_CREATE_NAME_STRING, "brr_dxc") &&
                    SDL_SetNumberProperty(p, SDL_PROP_THREAD_CREATE_STACKSIZE_NUMBER, STACK_BYTES);
    SDL_Thread* t = set ? SDL_CreateThreadWithProperties(p) : NULL;
    SDL_DestroyProperties(p);
    if (t)
        SDL_WaitThread(t, NULL);
    return t != NULL;
}

void* brr_dxc_compile(brr_dxc* d, int stage, int spirv, const char* hlsl, size_t len, size_t* size)
{
    /* Without -fvk-use-dx-position-w, SPIR-V's SV_Position.w is 1 / w where DXIL's is w. -Od leaves optimising SPIR-V
     * to the driver, which does it anyway. It cut DXC's time to a thirtieth for 1000 instructions, but does little for
     * a program that samples textures. */
    const wchar_t* args[] = {L"-T", stage == BRR_VERTEX ? L"vs_6_0" : L"ps_6_0", L"-E", L"main", L"-HV", L"2021",
                             L"-spirv", L"-fvk-use-dx-position-w", L"-Od"};
    const source src = {hlsl, len, 65001}; /* UTF-8 */
    job j = {d->c, &src, args, spirv ? 9 : 6, NULL, -1};
    blob *code = NULL, *text = NULL;
    void* out = NULL;
    Sint32 status = -1;
    *size = 0;
    if (!run_with_stack(&j))
        return NULL;
    result* r = j.r;
    if (j.hr < 0 || !r) {
        SDL_SetError("DXC failed: 0x%08x", (unsigned)j.hr);
        return NULL;
    }
    if (r->v->status(r, &status) >= 0 && status >= 0 && r->v->object(r, &code) >= 0 && code) {
        const size_t n = code->v->size(code);
        out = SDL_malloc(n ? n : 1);
        if (out) {
            SDL_memcpy(out, code->v->data(code), n);
            *size = n;
        }
    } else if (r->v->errors(r, &text) >= 0 && text) {
        SDL_SetError("DXC: %.*s", (int)text->v->size(text), (const char*)text->v->data(text));
    } else {
        SDL_SetError("DXC failed: 0x%08x", (unsigned)status);
    }
    if (code)
        code->v->release(code);
    if (text)
        text->v->release(text);
    r->v->release(r);
    return out;
}
