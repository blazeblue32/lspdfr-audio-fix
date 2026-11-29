/*
 * LSPDFRAudioFix.asi - stops LSPDFR running the audio server out of resources under Wine 11.
 *
 * LSPDFR calls DirectSoundCreate8 for every sound and never releases the object.
 * Wine 11 gives each of those objects its own device, mixer thread and audio stream.
 *
 * This redirects DirectSoundCreate8. A caller asking for the default device gets a
 * small stand-in object that forwards to one shared DirectSound object. Each caller
 * gets a different pointer because SlimDX throws if it sees the same one twice.
 *
 * Difference from real DirectSound: releasing a stand-in does not destroy the sound
 * buffers created through it. They live until their own owner releases them.
 *
 * Memory cleanup: LSPDFR never frees its sound buffers either. Once one of them has
 * been stopped for a while, its sample data is discarded (MEM_RESET). The buffer
 * stays valid and every call on it still works, but playing it again would be mostly
 * silent. LSPDFR plays each buffer once. Settings go in LSPDFRAudioFix.ini:
 *
 *   [LSPDFRAudioFix]
 *   CleanupMemory=1          0 turns the cleanup off
 *   CleanupDelaySeconds=30   how long a sound must have been stopped
 *
 * Build: ./build.sh
 */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <mmsystem.h>
#include <dsound.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

/* The buffer settings LSPDFR uses. Only buffers with exactly these are cleaned up. */
#define LSPDFR_FLAGS (DSBCAPS_GETCURRENTPOSITION2 | DSBCAPS_CTRLPOSITIONNOTIFY | DSBCAPS_CTRLVOLUME)
#define SWEEP_MS 5000
#define PAGE_BYTES 4096

typedef HRESULT (WINAPI *get_class_object_fn)(REFCLSID, REFIID, void **);

typedef struct {
    IDirectSound8 iface;
    LONG ref;
} stand_in;

typedef struct {
    IDirectSoundBuffer *buffer; /* we hold a reference while it is listed */
    ULONGLONG stopped_since;    /* 0 while playing, or not yet seen stopped */
} tracked_buffer;

static const GUID NULL_DEVICE; /* all zeroes: same meaning as no device */
static HINSTANCE g_self;
static get_class_object_fn g_get_class_object;
static SRWLOCK g_lock = SRWLOCK_INIT;
static IDirectSound8 *g_shared; /* never released: lives as long as the game */
static LONG g_served;
static FILE *g_log;
static BOOL g_cleanup;            /* both set before the redirect, then read only */
static ULONGLONG g_cleanup_delay_ms;
static SRWLOCK g_buffers_lock = SRWLOCK_INIT;
static tracked_buffer *g_buffers; /* sounds whose data has not been discarded yet */
static size_t g_buffer_count, g_buffer_room;

static void log_line(const char *fmt, ...)
{
    SYSTEMTIME t;
    va_list args;

    if (!g_log) return;
    GetLocalTime(&t);
    fprintf(g_log, "[%02d:%02d:%02d] ", t.wHour, t.wMinute, t.wSecond);
    va_start(args, fmt);
    vfprintf(g_log, fmt, args);
    va_end(args);
    fputc('\n', g_log);
    fflush(g_log);
}

/* Does what DirectSoundCreate8 does, without going through the redirected export. */
static HRESULT create_real(const GUID *device, IDirectSound8 **out)
{
    IClassFactory *factory = NULL;
    IDirectSound8 *ds = NULL;
    HRESULT hr;

    hr = g_get_class_object(&CLSID_DirectSound8, &IID_IClassFactory, (void **)&factory);
    if (FAILED(hr)) return hr;
    hr = IClassFactory_CreateInstance(factory, NULL, &IID_IDirectSound8, (void **)&ds);
    IClassFactory_Release(factory);
    if (FAILED(hr)) return hr;
    hr = IDirectSound8_Initialize(ds, device);
    if (FAILED(hr)) {
        IDirectSound8_Release(ds);
        return hr;
    }
    *out = ds;
    return DS_OK;
}

static void track_buffer(IDirectSoundBuffer *buffer)
{
    AcquireSRWLockExclusive(&g_buffers_lock);
    if (g_buffer_count == g_buffer_room) {
        size_t room = g_buffer_room ? g_buffer_room * 2 : 64;
        tracked_buffer *grown = g_buffers
                ? HeapReAlloc(GetProcessHeap(), 0, g_buffers, room * sizeof(*grown))
                : HeapAlloc(GetProcessHeap(), 0, room * sizeof(*grown));
        if (grown) {
            g_buffers = grown;
            g_buffer_room = room;
        }
    }
    if (g_buffer_count < g_buffer_room) {
        IDirectSoundBuffer_AddRef(buffer);
        g_buffers[g_buffer_count].buffer = buffer;
        g_buffers[g_buffer_count].stopped_since = 0;
        g_buffer_count++;
    }
    ReleaseSRWLockExclusive(&g_buffers_lock);
}

static void untrack_buffer(IDirectSoundBuffer *buffer)
{
    size_t i;

    AcquireSRWLockExclusive(&g_buffers_lock);
    for (i = 0; i < g_buffer_count; i++) {
        if (g_buffers[i].buffer == buffer) {
            IDirectSoundBuffer_Release(buffer);
            g_buffers[i] = g_buffers[--g_buffer_count];
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_buffers_lock);
}

/*
 * Tells the system a buffer's sample data is no longer needed. The memory stays
 * allocated and accessible. Only whole pages inside this buffer's data are touched.
 * Returns the number of bytes discarded.
 */
static SIZE_T discard_samples(IDirectSoundBuffer *buffer)
{
    void *data;
    DWORD size;
    ULONG_PTR first, end;
    SIZE_T discarded = 0;

    if (FAILED(IDirectSoundBuffer_Lock(buffer, 0, 0, &data, &size, NULL, NULL, DSBLOCK_ENTIREBUFFER)))
        return 0;
    first = ((ULONG_PTR)data + PAGE_BYTES - 1) & ~(ULONG_PTR)(PAGE_BYTES - 1);
    end = ((ULONG_PTR)data + size) & ~(ULONG_PTR)(PAGE_BYTES - 1);
    if (end > first && VirtualAlloc((void *)first, end - first, MEM_RESET, PAGE_READWRITE))
        discarded = end - first;
    IDirectSoundBuffer_Unlock(buffer, data, size, NULL, 0);
    return discarded;
}

/* Every few seconds, discards the data of sounds that have stayed stopped long enough. */
static DWORD WINAPI sweep(LPVOID unused)
{
    unsigned long cleaned = 0;
    unsigned long long bytes = 0;

    (void)unused;
    for (;;) {
        unsigned long before = cleaned, held;
        ULONGLONG now;
        size_t i = 0;

        Sleep(SWEEP_MS);
        now = GetTickCount64();
        AcquireSRWLockExclusive(&g_buffers_lock);
        while (i < g_buffer_count) {
            tracked_buffer *entry = &g_buffers[i];
            DWORD status = 0;

            if (FAILED(IDirectSoundBuffer_GetStatus(entry->buffer, &status))
                    || (status & DSBSTATUS_PLAYING)) {
                entry->stopped_since = 0;
                i++;
            } else if (!entry->stopped_since) {
                entry->stopped_since = now;
                i++;
            } else if (now - entry->stopped_since < g_cleanup_delay_ms) {
                i++;
            } else {
                SIZE_T discarded = discard_samples(entry->buffer);
                if (discarded) {
                    cleaned++;
                    bytes += discarded;
                }
                /* Done with it: drop our reference and take it off the list. */
                IDirectSoundBuffer_Release(entry->buffer);
                *entry = g_buffers[--g_buffer_count];
            }
        }
        held = (unsigned long)g_buffer_count;
        ReleaseSRWLockExclusive(&g_buffers_lock);

        /* Log the first cleanup, then each time another 25 have been passed. */
        if (cleaned != before && (!before || cleaned / 25 != before / 25))
            log_line("Memory cleanup: %lu finished sounds, %lu KB discarded, %lu not yet due",
                    cleaned, (unsigned long)(bytes / 1024), held);
    }
    return 0; /* not reached: runs for as long as the game does */
}

static HRESULT WINAPI si_QueryInterface(IDirectSound8 *This, REFIID riid, void **out)
{
    if (!out) return E_POINTER;
    if (IsEqualGUID(riid, &IID_IUnknown) || IsEqualGUID(riid, &IID_IDirectSound)
            || IsEqualGUID(riid, &IID_IDirectSound8)) {
        IDirectSound8_AddRef(This);
        *out = This;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI si_AddRef(IDirectSound8 *This)
{
    return InterlockedIncrement(&((stand_in *)This)->ref);
}

static ULONG WINAPI si_Release(IDirectSound8 *This)
{
    ULONG ref = InterlockedDecrement(&((stand_in *)This)->ref);
    if (!ref) HeapFree(GetProcessHeap(), 0, This);
    return ref;
}

static HRESULT WINAPI si_CreateSoundBuffer(IDirectSound8 *This, LPCDSBUFFERDESC desc,
        LPDIRECTSOUNDBUFFER *buffer, LPUNKNOWN outer)
{
    HRESULT hr = IDirectSound8_CreateSoundBuffer(g_shared, desc, buffer, outer);
    (void)This;
    if (FAILED(hr))
        log_line("CreateSoundBuffer failed: %08lx", (unsigned long)hr);
    else if (g_cleanup && desc && desc->dwFlags == LSPDFR_FLAGS)
        track_buffer(*buffer);
    return hr;
}

static HRESULT WINAPI si_GetCaps(IDirectSound8 *This, LPDSCAPS caps)
{
    (void)This;
    return IDirectSound8_GetCaps(g_shared, caps);
}

static HRESULT WINAPI si_DuplicateSoundBuffer(IDirectSound8 *This, LPDIRECTSOUNDBUFFER original,
        LPDIRECTSOUNDBUFFER *duplicate)
{
    (void)This;
    /* A duplicate shares the original's sample data, so that data must be kept. */
    if (g_cleanup) untrack_buffer(original);
    return IDirectSound8_DuplicateSoundBuffer(g_shared, original, duplicate);
}

static HRESULT WINAPI si_SetCooperativeLevel(IDirectSound8 *This, HWND window, DWORD level)
{
    (void)This;
    return IDirectSound8_SetCooperativeLevel(g_shared, window, level);
}

static HRESULT WINAPI si_Compact(IDirectSound8 *This)
{
    (void)This;
    return IDirectSound8_Compact(g_shared);
}

static HRESULT WINAPI si_GetSpeakerConfig(IDirectSound8 *This, LPDWORD config)
{
    (void)This;
    return IDirectSound8_GetSpeakerConfig(g_shared, config);
}

static HRESULT WINAPI si_SetSpeakerConfig(IDirectSound8 *This, DWORD config)
{
    (void)This;
    return IDirectSound8_SetSpeakerConfig(g_shared, config);
}

static HRESULT WINAPI si_Initialize(IDirectSound8 *This, LPCGUID device)
{
    (void)This;
    (void)device;
    return DSERR_ALREADYINITIALIZED;
}

static HRESULT WINAPI si_VerifyCertification(IDirectSound8 *This, LPDWORD certified)
{
    (void)This;
    return IDirectSound8_VerifyCertification(g_shared, certified);
}

static IDirectSound8Vtbl stand_in_vtbl = {
    si_QueryInterface,
    si_AddRef,
    si_Release,
    si_CreateSoundBuffer,
    si_GetCaps,
    si_DuplicateSoundBuffer,
    si_SetCooperativeLevel,
    si_Compact,
    si_GetSpeakerConfig,
    si_SetSpeakerConfig,
    si_Initialize,
    si_VerifyCertification
};

static HRESULT WINAPI fixed_DirectSoundCreate8(LPCGUID device, LPDIRECTSOUND8 *out, LPUNKNOWN outer)
{
    HRESULT hr = DS_OK;
    stand_in *object;
    LONG served;

    if (!out) return DSERR_INVALIDPARAM;
    *out = NULL;
    if (outer) return DSERR_NOAGGREGATION;

    /* A caller naming a specific device gets an ordinary object of its own. */
    if (device && !IsEqualGUID(device, &NULL_DEVICE) && !IsEqualGUID(device, &DSDEVID_DefaultPlayback))
        return create_real(device, out);

    AcquireSRWLockExclusive(&g_lock);
    if (!g_shared) {
        hr = create_real(NULL, &g_shared);
        if (SUCCEEDED(hr)) log_line("Created the shared DirectSound device");
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (FAILED(hr)) {
        log_line("Could not create the shared device: %08lx", (unsigned long)hr);
        return hr;
    }

    object = HeapAlloc(GetProcessHeap(), 0, sizeof(*object));
    if (!object) return DSERR_OUTOFMEMORY;
    object->iface.lpVtbl = &stand_in_vtbl;
    object->ref = 1;
    *out = &object->iface;

    served = InterlockedIncrement(&g_served);
    if (served == 1 || served % 25 == 0)
        log_line("Requests served by the shared device: %ld", served);
    return DS_OK;
}

/* Overwrites the start of a function with an absolute jump (x64: jmp [rip+0]). */
static BOOL redirect(void *target, void *replacement)
{
    unsigned char jump[14] = { 0xFF, 0x25, 0, 0, 0, 0 };
    DWORD old;

    memcpy(jump + 6, &replacement, sizeof(replacement));
    if (!VirtualProtect(target, sizeof(jump), PAGE_EXECUTE_READWRITE, &old)) return FALSE;
    memcpy(target, jump, sizeof(jump));
    VirtualProtect(target, sizeof(jump), old, &old);
    FlushInstructionCache(GetCurrentProcess(), target, sizeof(jump));
    return TRUE;
}

/* This module's path with another three-letter extension. */
static BOOL sibling_path(wchar_t path[MAX_PATH], const wchar_t *extension)
{
    wchar_t *dot;
    DWORD length = GetModuleFileNameW(g_self, path, MAX_PATH);

    if (!length || length >= MAX_PATH) return FALSE;
    dot = wcsrchr(path, L'.');
    if (!dot || dot + 4 >= path + MAX_PATH) return FALSE;
    wcscpy(dot, extension);
    return TRUE;
}

static void open_log(void)
{
    wchar_t path[MAX_PATH];

    if (sibling_path(path, L".log")) g_log = _wfopen(path, L"w");
}

/* A missing .ini file or setting means the default. */
static void read_settings(void)
{
    wchar_t path[MAX_PATH];
    UINT seconds;

    if (!sibling_path(path, L".ini")) return;
    g_cleanup = GetPrivateProfileIntW(L"LSPDFRAudioFix", L"CleanupMemory", 1, path) != 0;
    seconds = GetPrivateProfileIntW(L"LSPDFRAudioFix", L"CleanupDelaySeconds", 30, path);
    if (seconds < 1 || seconds > 3600) seconds = 30;
    g_cleanup_delay_ms = (ULONGLONG)seconds * 1000;
}

static DWORD WINAPI install(LPVOID unused)
{
    HMODULE dsound, pinned;
    void *target;

    (void)unused;
    open_log();
    read_settings();
    /* The redirected export points into this module, so it must never unload. */
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            (LPCWSTR)(void *)fixed_DirectSoundCreate8, &pinned);

    dsound = LoadLibraryW(L"dsound.dll");
    if (!dsound) {
        log_line("Not installed: dsound.dll did not load (error %lu)", GetLastError());
        return 1;
    }
    g_get_class_object = (get_class_object_fn)(void *)GetProcAddress(dsound, "DllGetClassObject");
    target = (void *)GetProcAddress(dsound, "DirectSoundCreate8");
    if (!g_get_class_object || !target) {
        log_line("Not installed: dsound.dll is missing a required export");
        return 1;
    }
    if (!redirect(target, (void *)fixed_DirectSoundCreate8)) {
        log_line("Not installed: could not patch DirectSoundCreate8 (error %lu)", GetLastError());
        return 1;
    }
    log_line("Installed: DirectSoundCreate8 now shares one device");
    if (g_cleanup) {
        HANDLE thread = CreateThread(NULL, 0, sweep, NULL, 0, NULL);
        if (thread) {
            CloseHandle(thread);
            log_line("Memory cleanup on: %lu seconds after a sound stops",
                    (unsigned long)(g_cleanup_delay_ms / 1000));
        } else {
            g_cleanup = FALSE;
            log_line("Memory cleanup off: could not start its thread (error %lu)", GetLastError());
        }
    } else {
        log_line("Memory cleanup off");
    }
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        HANDLE thread;
        g_self = instance;
        DisableThreadLibraryCalls(instance);
        /* LoadLibrary is unsafe here, so install from a thread. */
        thread = CreateThread(NULL, 0, install, NULL, 0, NULL);
        if (thread) CloseHandle(thread);
    }
    return TRUE;
}
