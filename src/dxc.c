/* SPDX-License-Identifier: MPL-2.0 */
/* The renderer's side of the helper program that runs DXC (shader_compiler.c). */
#include "dxc.h"

#include "dxc_pipe.h"

#include <SDL3/SDL.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#define START_LIMIT_MS 30000 /* a virus scanner can hold up a program's start for seconds */

struct brr_dxc {
    char* path;
    Uint32 limit_ms;
    /* The helper, NULL after a compile that ended it; the next compile starts it again. */
#ifdef _WIN32
    HANDLE helper, to, from; /* its process, and the other ends of its stdin and stdout */
#else
    SDL_Process* helper;
#endif
};

/* The helper's process and pipes. send_some and receive_some move what they can without waiting, 0 bytes included, and
 * return false once the pipe is closed. */
#ifdef _WIN32
#define PIPE_BYTES (1 << 16) /* most programs and shaders then go over in one piece, which saves waits of 1 ms */

/* SDL_CreateProcess gives a new process every inheritable handle of this one, such as each file the game has open
 * through fopen. The helper would keep those files open, and the game could not rename or delete them. Here it gets its
 * own ends of the two pipes and nothing else. */
static bool spawn(brr_dxc* d)
{
    HANDLE theirs[2] = {NULL, NULL};
    DWORD no_wait = PIPE_NOWAIT;
    SIZE_T size = 0;
    PROCESS_INFORMATION process;
    STARTUPINFOEXW info;
    SDL_zero(process);
    SDL_zero(info);
    InitializeProcThreadAttributeList(NULL, 1, 0, &size); /* fails, but gives the size */
    const LPPROC_THREAD_ATTRIBUTE_LIST list = SDL_malloc(size);
    wchar_t* path = (wchar_t*)SDL_iconv_string("UTF-16LE", "UTF-8", d->path, SDL_strlen(d->path) + 1);
    const bool listed = list && InitializeProcThreadAttributeList(list, 1, 0, &size);
    d->to = d->from = NULL;
    bool ok = path && listed && CreatePipe(&theirs[0], &d->to, NULL, PIPE_BYTES) &&
              CreatePipe(&d->from, &theirs[1], NULL, PIPE_BYTES) &&
              SetNamedPipeHandleState(d->to, &no_wait, NULL, NULL) &&
              SetNamedPipeHandleState(d->from, &no_wait, NULL, NULL) &&
              SetHandleInformation(theirs[0], HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT) &&
              SetHandleInformation(theirs[1], HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT) &&
              UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, theirs, sizeof theirs, NULL, NULL);
    info.StartupInfo.cb = sizeof info;
    info.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    info.StartupInfo.hStdInput = theirs[0];
    info.StartupInfo.hStdOutput = theirs[1];
    info.lpAttributeList = list;
    /* CREATE_NO_WINDOW: a console program would otherwise open a console window over the game. */
    ok = ok && CreateProcessW(path, NULL, NULL, NULL, TRUE, CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, NULL, NULL,
                              &info.StartupInfo, &process);
    if (ok) {
        d->helper = process.hProcess;
        CloseHandle(process.hThread);
    } else {
        if (path && list) /* else SDL has set the error */
            SDL_SetError("Windows error %lu", GetLastError());
        if (d->to)
            CloseHandle(d->to);
        if (d->from)
            CloseHandle(d->from);
    }
    for (int i = 0; i < 2; i++)
        if (theirs[i])
            CloseHandle(theirs[i]);
    if (listed)
        DeleteProcThreadAttributeList(list);
    SDL_free(list);
    SDL_free(path);
    return ok;
}

static void stop(brr_dxc* d)
{
    TerminateProcess(d->helper, 1);
    CloseHandle(d->helper);
    CloseHandle(d->to);
    CloseHandle(d->from);
    d->helper = NULL;
}

static bool has_ended(brr_dxc* d) { return WaitForSingleObject(d->helper, 0) == WAIT_OBJECT_0; }

static bool send_some(brr_dxc* d, const Uint8* bytes, size_t size, size_t* moved)
{
    DWORD n = 0;
    const bool open = WriteFile(d->to, bytes, (DWORD)size, &n, NULL);
    *moved = n;
    return open;
}

static bool receive_some(brr_dxc* d, Uint8* bytes, size_t size, size_t* moved)
{
    DWORD n = 0;
    const bool open = ReadFile(d->from, bytes, (DWORD)size, &n, NULL) || GetLastError() == ERROR_NO_DATA;
    *moved = n;
    return open;
}

#else

static bool spawn(brr_dxc* d)
{
    d->helper = SDL_CreateProcess((const char*[]){d->path, NULL}, true);
    return d->helper != NULL;
}

static void stop(brr_dxc* d)
{
    SDL_KillProcess(d->helper, true);
    /* Waited for so that no zombie stays, but not for ever: a process stuck in a system call ends only after it. */
    for (int i = 0; i < 500 && !SDL_WaitProcess(d->helper, false, NULL); i++)
        SDL_Delay(1);
    SDL_DestroyProcess(d->helper);
    d->helper = NULL;
}

static bool has_ended(brr_dxc* d) { return SDL_WaitProcess(d->helper, false, NULL); }

static bool send_some(brr_dxc* d, const Uint8* bytes, size_t size, size_t* moved)
{
    SDL_IOStream* to = SDL_GetProcessInput(d->helper);
    *moved = SDL_WriteIO(to, bytes, size);
    return *moved || SDL_GetIOStatus(to) == SDL_IO_STATUS_NOT_READY;
}

static bool receive_some(brr_dxc* d, Uint8* bytes, size_t size, size_t* moved)
{
    SDL_IOStream* from = SDL_GetProcessOutput(d->helper);
    *moved = SDL_ReadIO(from, bytes, size);
    return *moved || SDL_GetIOStatus(from) == SDL_IO_STATUS_NOT_READY;
}

#endif

/* Sends `size` bytes and waits for the reply. Returns the bytes that follow it, for SDL_free. NULL, with the helper
 * stopped, when that takes longer than limit_ms, when the helper ends, or when the reply makes no sense. */
static Uint8* exchange(brr_dxc* d, const Uint8* message, size_t size, Uint32 limit_ms, brr_dxc_reply* reply)
{
    const Uint64 end = SDL_GetTicks() + limit_ms;
    size_t sent = 0, got = 0, need = sizeof *reply, room = 4096;
    Uint8* buf = SDL_malloc(room);
    while (buf && got < need) {
        /* Asked because another process that the game starts can hold the helper's end of a pipe open, and asked before
         * the read because the reply can come just before the end. */
        const bool ended = has_ended(d);
        bool open;
        size_t n;
        if (sent < size) {
            open = send_some(d, message + sent, size - sent, &n);
            sent += n;
        } else {
            open = receive_some(d, buf + got, room - got, &n);
            got += n;
        }
        if (!n && (ended || !open)) {
            stop(d);
            SDL_SetError("the shader compiler ended before its reply");
            break;
        }
        if (!n && SDL_GetTicks() >= end) {
            stop(d);
            SDL_SetError("no reply from the shader compiler within %u ms", (unsigned)limit_ms);
            break;
        }
        if (!n)
            SDL_Delay(1);
        if (got < sizeof *reply)
            continue;
        SDL_memcpy(reply, buf, sizeof *reply);
        need = sizeof *reply + reply->size;
        if (reply->size > BRR_DXC_MAX_BYTES || got > need) {
            stop(d);
            SDL_SetError("the shader compiler's reply makes no sense");
            break;
        }
        if (room < need) {
            room = need;
            Uint8* more = SDL_realloc(buf, room);
            if (!more)
                break;
            buf = more;
        }
    }
    if (buf && got == need) {
        SDL_memmove(buf, buf + sizeof *reply, reply->size);
        return buf;
    }
    if (d->helper) { /* out of memory: the rest of this reply would be read as the next one */
        stop(d);
        SDL_OutOfMemory();
    }
    SDL_free(buf);
    return NULL;
}

static bool start(brr_dxc* d)
{
    if (!spawn(d))
        return SDL_SetError("can't start %s: %s", d->path, SDL_GetError());
    brr_dxc_reply r;
    Uint8* text = exchange(d, NULL, 0, START_LIMIT_MS, &r);
    const bool ok = text && r.ok;
    if (text && !ok) {
        stop(d);
        SDL_SetError("%.*s", (int)r.size, (const char*)text);
    }
    SDL_free(text);
    return ok;
}

brr_dxc* brr_dxc_open(uint32_t limit_ms)
{
    const char* base = SDL_GetBasePath();
    brr_dxc* d = SDL_calloc(1, sizeof *d);
    if (d && base && SDL_asprintf(&d->path, "%s" BRR_DXC_HELPER, base) >= 0) {
        d->limit_ms = limit_ms;
        if (start(d))
            return d;
    }
    brr_dxc_close(d);
    return NULL;
}

void brr_dxc_close(brr_dxc* d)
{
    if (!d)
        return;
    if (d->helper)
        stop(d);
    SDL_free(d->path);
    SDL_free(d);
}

void* brr_dxc_compile(brr_dxc* d, int stage, int spirv, const char* hlsl, size_t len, size_t* size)
{
    const brr_dxc_request rq = {(uint32_t)stage, spirv != 0, len};
    *size = 0;
    if (len > BRR_DXC_MAX_BYTES) {
        SDL_SetError("the HLSL text is too long");
        return NULL;
    }
    if (!d->helper && !start(d))
        return NULL;
    Uint8* message = SDL_malloc(sizeof rq + len);
    if (!message)
        return NULL;
    SDL_memcpy(message, &rq, sizeof rq);
    SDL_memcpy(message + sizeof rq, hlsl, len);
    brr_dxc_reply r;
    Uint8* out = exchange(d, message, sizeof rq + len, d->limit_ms, &r);
    SDL_free(message);
    if (out && r.ok) {
        *size = r.size;
        return out;
    }
    if (out)
        SDL_SetError("DXC: %.*s", (int)r.size, (const char*)out);
    SDL_free(out);
    return NULL;
}
