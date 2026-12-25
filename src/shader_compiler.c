/* SPDX-License-Identifier: MPL-2.0 */
/* The helper program that runs DXC for brr_dxc (dxc.c). DXC can't cancel a compile, and a crash inside it ends its
 * process. Here both cost only this process, which the renderer starts again. DXC is called through its COM interfaces
 * (dxcapi.h), which are declared by hand because that header is C++. */
#include "dxc_pipe.h"
#include "program.h"

#include <SDL3/SDL.h>
#include <stdio.h>
#include <wchar.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <fcntl.h>
#include <io.h>
#define COM __stdcall
#define DXC_LIBRARY "dxcompiler.dll"
#else
#include <unistd.h>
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

static void reply(int ok, const void* data, size_t size)
{
    const brr_dxc_reply r = {ok != 0, (uint32_t)size};
    fwrite(&r, sizeof r, 1, stdout);
    fwrite(data, 1, size, stdout);
    fflush(stdout);
}

static void reply_error(void)
{
    const char* text = SDL_GetError();
    reply(0, text, SDL_strlen(text));
}

static compiler* load_dxc(void)
{
    const char* base = SDL_GetBasePath();
    char* path = NULL;
    if (!base || SDL_asprintf(&path, "%s" DXC_LIBRARY, base) < 0)
        return NULL;
    SDL_SharedObject* lib = SDL_LoadObject(path);
    SDL_free(path);
    const create_fn create = lib ? (create_fn)SDL_LoadFunction(lib, "DxcCreateInstance") : NULL;
    compiler* c = NULL;
    if (create && (create(&k_clsid_compiler, &k_iid_compiler3, (void**)&c) < 0 || !c)) {
        SDL_SetError("%s has no IDxcCompiler3", DXC_LIBRARY);
        return NULL;
    }
    return c;
}

typedef struct job {
    compiler* c;
    brr_dxc_request rq;
    char* hlsl;
} job;

static int SDLCALL compile(void* user)
{
    job* j = user;
    /* Without -fvk-use-dx-position-w, SPIR-V's SV_Position.w is 1 / w where DXIL's is w. -Od leaves optimising SPIR-V
     * to the driver, which does it anyway. It cut DXC's time to a thirtieth for 1000 instructions, but does little for
     * a program that samples textures. */
    const wchar_t* args[] = {L"-T", j->rq.stage == BRR_VERTEX ? L"vs_6_0" : L"ps_6_0", L"-E", L"main", L"-HV", L"2021",
                             L"-spirv", L"-fvk-use-dx-position-w", L"-Od"};
    const source src = {j->hlsl, (size_t)j->rq.size, 65001}; /* UTF-8 */
    result* r = NULL;
    blob *code = NULL, *text = NULL;
    Sint32 status = -1;
    const Sint32 hr = j->c->v->compile(j->c, &src, args, j->rq.spirv ? 9 : 6, NULL, &k_iid_result, (void**)&r);
    if (hr < 0 || !r) {
        SDL_SetError("0x%08x", (unsigned)hr);
        reply_error();
    } else if (r->v->status(r, &status) >= 0 && status >= 0 && r->v->object(r, &code) >= 0 && code) {
        reply(1, code->v->data(code), code->v->size(code));
    } else if (r->v->errors(r, &text) >= 0 && text) {
        reply(0, text->v->data(text), text->v->size(text));
    } else {
        SDL_SetError("0x%08x", (unsigned)status);
        reply_error();
    }
    if (code)
        code->v->release(code);
    if (text)
        text->v->release(text);
    if (r)
        r->v->release(r);
    SDL_free(j->hlsl);
    return 0;
}

/* DXC recurses along chains of instructions, and a program of BRR_HLSL_MAX_INS can overflow a default stack of 1 MiB,
 * which would end the process. */
static SDL_Thread* start_with_stack(job* j)
{
    const SDL_PropertiesID p = SDL_CreateProperties();
    const int set = SDL_SetPointerProperty(p, SDL_PROP_THREAD_CREATE_ENTRY_FUNCTION_POINTER, (void*)compile) &&
                    SDL_SetPointerProperty(p, SDL_PROP_THREAD_CREATE_USERDATA_POINTER, j) &&
                    SDL_SetStringProperty(p, SDL_PROP_THREAD_CREATE_NAME_STRING, "brr_dxc") &&
                    SDL_SetNumberProperty(p, SDL_PROP_THREAD_CREATE_STACKSIZE_NUMBER, STACK_BYTES);
    SDL_Thread* t = set ? SDL_CreateThreadWithProperties(p) : NULL;
    SDL_DestroyProperties(p);
    return t;
}

/* Ends the process at once, even in the middle of a compile. exit() would run DXC's clean-up while DXC still works. */
static void end_now(void)
{
#ifdef _WIN32
    TerminateProcess(GetCurrentProcess(), 0);
#else
    _exit(0);
#endif
}

int main(void)
{
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    /* After a crash, end without Windows' error window, which would keep the process and the player waiting. */
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
#endif
    setvbuf(stdin, NULL, _IONBF, 0); /* the text then arrives in one read instead of one for every 4 KiB */
    static job j;
    j.c = load_dxc();
    if (!j.c) {
        reply_error();
        return 1;
    }
    reply(1, "", 0);
    /* This thread waits for the next request while the other one compiles. When the program that started this one ends,
     * even by a crash, stdin ends too, and a compile that nobody waits for any more stops. */
    SDL_Thread* t = NULL;
    brr_dxc_request rq;
    while (fread(&rq, sizeof rq, 1, stdin) == 1) {
        SDL_WaitThread(t, NULL); /* it has sent its reply, or there would be no new request */
        j.rq = rq;
        j.hlsl = j.rq.size <= BRR_DXC_MAX_BYTES ? SDL_malloc((size_t)j.rq.size + 1) : NULL;
        if (!j.hlsl || fread(j.hlsl, 1, (size_t)j.rq.size, stdin) != j.rq.size)
            break;
        t = start_with_stack(&j);
        if (!t) {
            SDL_free(j.hlsl);
            reply_error();
        }
    }
    end_now();
    return 0;
}
