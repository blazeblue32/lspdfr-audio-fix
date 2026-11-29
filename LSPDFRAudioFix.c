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

typedef HRESULT (WINAPI *get_class_object_fn)(REFCLSID, REFIID, void **);

typedef struct {
    IDirectSound8 iface;
    LONG ref;
} stand_in;

static const GUID NULL_DEVICE; /* all zeroes: same meaning as no device */
static HINSTANCE g_self;
static get_class_object_fn g_get_class_object;
static SRWLOCK g_lock = SRWLOCK_INIT;
static IDirectSound8 *g_shared; /* never released: lives as long as the game */
static LONG g_served;
static FILE *g_log;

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
    if (FAILED(hr)) log_line("CreateSoundBuffer failed: %08lx", (unsigned long)hr);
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

static void open_log(void)
{
    wchar_t path[MAX_PATH];
    wchar_t *dot;
    DWORD length = GetModuleFileNameW(g_self, path, MAX_PATH);

    if (!length || length >= MAX_PATH) return;
    dot = wcsrchr(path, L'.');
    if (!dot || dot + 4 >= path + MAX_PATH) return;
    wcscpy(dot, L".log");
    g_log = _wfopen(path, L"w");
}

static DWORD WINAPI install(LPVOID unused)
{
    HMODULE dsound, pinned;
    void *target;

    (void)unused;
    open_log();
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
