/*
 * Texture dumps and replacement packs for the D3D11 back end. See
 * tex_pack.h. PNG files are read and written with WIC.
 */
#include "tex_pack.h"

#define COBJMACROS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wincodec.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── Key table ─────────────────────────────────────────────────────────── */

typedef struct {
    uint64_t key;               /* 0: empty */
    char    *path;              /* pack file; NULL in the dump table */
    int      logged;
    int      state;             /* SLOT_IDLE, _QUEUED or _FAILED (s_q_lock) */
} Slot;

enum { SLOT_IDLE, SLOT_QUEUED, SLOT_FAILED };

typedef struct {
    Slot    *slot;
    uint32_t cap, n;            /* cap is a power of two */
} Table;

static Table s_pack, s_dumped;
static char  s_dump_dir[MAX_PATH];
static int   s_on;

static Slot *table_find(Table *t, uint64_t key)
{
    uint32_t i;
    if (!t->cap)
        return NULL;
    for (i = (uint32_t)(key ^ (key >> 32)) & (t->cap - 1);; i = (i + 1) & (t->cap - 1)) {
        if (t->slot[i].key == key)
            return &t->slot[i];
        if (!t->slot[i].key)
            return NULL;
    }
}

static Slot *table_add(Table *t, uint64_t key)
{
    uint32_t i;
    if ((t->n + 1) * 2 > t->cap) {
        Table g;
        uint32_t k;
        g.cap = t->cap ? t->cap * 2 : 1024;
        g.n = 0;
        if ((g.slot = (Slot *)calloc(g.cap, sizeof(Slot))) == NULL)
            return NULL;
        for (k = 0; k < t->cap; k++)
            if (t->slot[k].key) {
                Slot *s = table_add(&g, t->slot[k].key);
                *s = t->slot[k];
            }
        free(t->slot);
        *t = g;
    }
    for (i = (uint32_t)(key ^ (key >> 32)) & (t->cap - 1); t->slot[i].key;
         i = (i + 1) & (t->cap - 1))
        if (t->slot[i].key == key)
            return &t->slot[i];
    t->slot[i].key = key;
    t->n++;
    return &t->slot[i];
}

/* ── Keys ──────────────────────────────────────────────────────────────── */

uint64_t tex_pack_key(const uint32_t *pix, uint32_t w, uint32_t h)
{
    const uint8_t *p = (const uint8_t *)pix;
    size_t n = (size_t)w * h * 4, i;
    uint64_t a = 0xCBF29CE484222325ull ^ ((uint64_t)w << 32 | h), b = 0x9E3779B97F4A7C15ull;
    for (i = 0; i + 16 <= n; i += 16) {
        uint64_t x, y;
        memcpy(&x, p + i, 8);
        memcpy(&y, p + i + 8, 8);
        a = (a ^ x) * 0x100000001B3ull; a ^= a >> 29;
        b = (b ^ y) * 0x100000001B3ull; b ^= b >> 31;
    }
    for (; i < n; i++)
        a = (a ^ p[i]) * 0x100000001B3ull;
    a ^= b * 0xC2B2AE3D27D4EB4Full;
    a ^= a >> 33;
    a *= 0xFF51AFD7ED558CCDull;
    a ^= a >> 33;
    return a ? a : 1;
}

/* The key a pack file's name ends with: "..._<16 hex>.png" or "<16 hex>.png". */
static int name_key(const char *name, uint64_t *key)
{
    size_t n = strlen(name), i;
    uint64_t k = 0;
    if (n < 20 || _stricmp(name + n - 4, ".png") != 0)
        return 0;
    for (i = n - 20; i < n - 4; i++) {
        char c = name[i];
        int d = c >= '0' && c <= '9' ? c - '0'
              : c >= 'a' && c <= 'f' ? c - 'a' + 10
              : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0)
            return 0;
        k = k << 4 | (uint64_t)d;
    }
    if (n > 20 && name[n - 21] != '_' && name[n - 21] != '-' && name[n - 21] != ' ')
        return 0;
    *key = k;
    return k != 0;
}

/* ── WIC ───────────────────────────────────────────────────────────────── */

static IWICImagingFactory *wic(void)
{
    static IWICImagingFactory *f;
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    (void)hr;                   /* S_FALSE / RPC_E_CHANGED_MODE: COM is up */
    if (!f && FAILED(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER,
                                      &IID_IWICImagingFactory, (void **)&f)))
        f = NULL;
    return f;
}

static int widen(const char *path, WCHAR *out, int cap)
{
    return MultiByteToWideChar(CP_ACP, 0, path, -1, out, cap) > 0;
}

/* Decodes with factory `f` (each decoding thread has its own). */
static uint32_t *png_load_with(IWICImagingFactory *f, const char *path, uint32_t *w,
                               uint32_t *h)
{
    IWICBitmapDecoder *dec = NULL;
    IWICBitmapFrameDecode *fr = NULL;
    IWICBitmapSource *src = NULL;
    uint32_t *pix = NULL;
    WCHAR wp[MAX_PATH];
    UINT cw, ch;

    if (!f || !widen(path, wp, MAX_PATH))
        return NULL;
    if (SUCCEEDED(IWICImagingFactory_CreateDecoderFromFilename(
            f, wp, NULL, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec))
        && SUCCEEDED(IWICBitmapDecoder_GetFrame(dec, 0, &fr))
        && SUCCEEDED(WICConvertBitmapSource(&GUID_WICPixelFormat32bppBGRA,
                                            (IWICBitmapSource *)fr, &src))
        && SUCCEEDED(IWICBitmapSource_GetSize(src, &cw, &ch))
        && cw && ch && cw <= 16384 && ch <= 16384
        && (pix = (uint32_t *)malloc((size_t)cw * ch * 4)) != NULL) {
        if (FAILED(IWICBitmapSource_CopyPixels(src, NULL, cw * 4, cw * ch * 4, (BYTE *)pix))) {
            free(pix);
            pix = NULL;
        } else {
            *w = cw;
            *h = ch;
        }
    }
    if (src) IWICBitmapSource_Release(src);
    if (fr) IWICBitmapFrameDecode_Release(fr);
    if (dec) IWICBitmapDecoder_Release(dec);
    return pix;
}

static uint32_t *png_load(const char *path, uint32_t *w, uint32_t *h)
{
    return png_load_with(wic(), path, w, h);
}

static int png_save(const char *path, const uint32_t *pix, uint32_t w, uint32_t h)
{
    IWICImagingFactory *f = wic();
    IWICStream *st = NULL;
    IWICBitmapEncoder *enc = NULL;
    IWICBitmapFrameEncode *fr = NULL;
    IPropertyBag2 *props = NULL;
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    WCHAR wp[MAX_PATH];
    int ok = 0;

    if (!f || !widen(path, wp, MAX_PATH))
        return 0;
    if (SUCCEEDED(IWICImagingFactory_CreateStream(f, &st))
        && SUCCEEDED(IWICStream_InitializeFromFilename(st, wp, GENERIC_WRITE))
        && SUCCEEDED(IWICImagingFactory_CreateEncoder(f, &GUID_ContainerFormatPng, NULL, &enc))
        && SUCCEEDED(IWICBitmapEncoder_Initialize(enc, (IStream *)st, WICBitmapEncoderNoCache))
        && SUCCEEDED(IWICBitmapEncoder_CreateNewFrame(enc, &fr, &props))
        && SUCCEEDED(IWICBitmapFrameEncode_Initialize(fr, props))
        && SUCCEEDED(IWICBitmapFrameEncode_SetSize(fr, w, h))
        && SUCCEEDED(IWICBitmapFrameEncode_SetPixelFormat(fr, &fmt))
        && IsEqualGUID(&fmt, &GUID_WICPixelFormat32bppBGRA)
        && SUCCEEDED(IWICBitmapFrameEncode_WritePixels(fr, h, w * 4, w * h * 4, (BYTE *)pix))
        && SUCCEEDED(IWICBitmapFrameEncode_Commit(fr))
        && SUCCEEDED(IWICBitmapEncoder_Commit(enc)))
        ok = 1;
    if (props) IPropertyBag2_Release(props);
    if (fr) IWICBitmapFrameEncode_Release(fr);
    if (enc) IWICBitmapEncoder_Release(enc);
    if (st) IWICStream_Release(st);
    return ok;
}

/* ── Pack and dump folders ─────────────────────────────────────────────── */

/* Adds every keyed PNG under `dir` to `t`; `paths`: keep where each is. */
static void index_dir(Table *t, int paths, const char *dir, int depth)
{
    char pat[MAX_PATH], sub[MAX_PATH];
    WIN32_FIND_DATAA fd;
    HANDLE hf;

    if (depth > 8 || snprintf(pat, sizeof pat, "%s\\*", dir) >= (int)sizeof pat)
        return;
    if ((hf = FindFirstFileA(pat, &fd)) == INVALID_HANDLE_VALUE)
        return;
    do {
        uint64_t key;
        if (fd.cFileName[0] == '.')
            continue;
        if (snprintf(sub, sizeof sub, "%s\\%s", dir, fd.cFileName) >= (int)sizeof sub)
            continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            index_dir(t, paths, sub, depth + 1);
        } else if (name_key(fd.cFileName, &key)) {
            Slot *s = table_add(t, key);
            if (s && paths && !s->path)
                s->path = _strdup(sub);
            else if (s && paths)
                fprintf(stderr, "  [TEXPACK] %s: key already given by %s\n", sub, s->path);
        }
    } while (FindNextFileA(hf, &fd));
    FindClose(hf);
}

static void make_dirs(const char *dir)
{
    char p[MAX_PATH];
    size_t i;
    snprintf(p, sizeof p, "%s", dir);
    for (i = 1; p[i]; i++)
        if (p[i] == '\\' || p[i] == '/') {
            char c = p[i];
            p[i] = '\0';
            CreateDirectoryA(p, NULL);
            p[i] = c;
        }
    CreateDirectoryA(p, NULL);
}

int tex_pack_init(void)
{
    const char *e;
    if ((e = getenv("RECOMP_GPU_TEX_PACK")) != NULL && *e) {
        DWORD a = GetFileAttributesA(e);
        if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) {
            fprintf(stderr, "  [TEXPACK] texture pack %s: no such folder\n", e);
        } else {
            index_dir(&s_pack, 1, e, 0);
            fprintf(stderr, "  [TEXPACK] texture pack %s: %u images\n", e, s_pack.n);
            if (s_pack.n)
                s_on = 1;
        }
    }
    if ((e = getenv("RECOMP_GPU_TEX_DUMP")) != NULL && *e) {
        snprintf(s_dump_dir, sizeof s_dump_dir, "%s", e);
        make_dirs(s_dump_dir);
        index_dir(&s_dumped, 0, s_dump_dir, 0);   /* from earlier runs: not rewritten */
        fprintf(stderr, "  [TEXPACK] dumping textures to %s\n", s_dump_dir);
        s_on = 1;
    }
    return s_on;
}

uint32_t *tex_pack_find(uint64_t key, uint32_t *w, uint32_t *h)
{
    Slot *s = table_find(&s_pack, key);
    uint32_t *pix;
    if (!s || !s->path)
        return NULL;
    if ((pix = png_load(s->path, w, h)) == NULL) {
        if (!s->logged)
            fprintf(stderr, "  [TEXPACK] %s: could not read\n", s->path);
        s->logged = 1;
        return NULL;
    }
    if (!s->logged)
        fprintf(stderr, "  [TEXPACK] %016llX -> %s (%ux%u)\n",
                (unsigned long long)key, s->path, *w, *h);
    s->logged = 1;
    return pix;
}

void tex_pack_dump(uint64_t key, const uint32_t *pix, uint32_t w, uint32_t h)
{
    char path[MAX_PATH];
    Slot *s;
    if (!s_dump_dir[0] || table_find(&s_dumped, key))
        return;
    if ((s = table_add(&s_dumped, key)) == NULL)
        return;
    snprintf(path, sizeof path, "%s\\%ux%u_%016llX.png", s_dump_dir, w, h,
             (unsigned long long)key);
    if (!png_save(path, pix, w, h))
        fprintf(stderr, "  [TEXPACK] could not write %s\n", path);
}

int tex_pack_save_png(const char *path, const uint32_t *pix, uint32_t w, uint32_t h)
{
    return png_save(path, pix, w, h);
}

/* ── Background decoding ───────────────────────────────────────────────────
 *
 * A pack image is a PNG of up to 4096x4096. Decoding one where the title
 * first draws its texture held up that frame for tens of milliseconds, a
 * stutter each time new scenery came into view. Worker threads decode
 * instead; the back end draws the title's own texture meanwhile and
 * collects finished images once a frame (tex_pack_poll). */

typedef struct Job {
    uint64_t    key;
    const char *path;           /* the slot's: never freed or moved */
    uint32_t   *pix, w, h;
    struct Job *next;
} Job;

static SRWLOCK            s_q_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE s_q_cv = CONDITION_VARIABLE_INIT;
static Job               *s_todo, *s_todo_tail, *s_done, *s_done_tail;
static int                s_workers;

static DWORD WINAPI decode_worker(LPVOID unused)
{
    IWICImagingFactory *f = NULL;
    (void)unused;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER,
                                &IID_IWICImagingFactory, (void **)&f)))
        f = NULL;
    for (;;) {
        Job *j;
        AcquireSRWLockExclusive(&s_q_lock);
        while (!s_todo)
            SleepConditionVariableSRW(&s_q_cv, &s_q_lock, INFINITE, 0);
        j = s_todo;
        s_todo = j->next;
        if (!s_todo)
            s_todo_tail = NULL;
        ReleaseSRWLockExclusive(&s_q_lock);

        j->pix = f ? png_load_with(f, j->path, &j->w, &j->h) : NULL;
        j->next = NULL;
        AcquireSRWLockExclusive(&s_q_lock);
        if (s_done_tail)
            s_done_tail->next = j;
        else
            s_done = j;
        s_done_tail = j;
        ReleaseSRWLockExclusive(&s_q_lock);
    }
}

int tex_pack_request(uint64_t key)
{
    Slot *s = table_find(&s_pack, key);
    Job *j;
    int queued = 0;

    if (!s || !s->path)
        return 0;
    AcquireSRWLockExclusive(&s_q_lock);
    if (s->state == SLOT_QUEUED) {
        queued = 1;
    } else if (s->state == SLOT_IDLE && (j = (Job *)calloc(1, sizeof *j)) != NULL) {
        if (!s_workers) {
            /* Two, below normal priority: the title's own threads come
             * first, and two keep up with a level's worth of new images. */
            int i;
            for (i = 0; i < 2; i++) {
                HANDLE th = CreateThread(NULL, 0, decode_worker, NULL, 0, NULL);
                if (th) {
                    SetThreadPriority(th, THREAD_PRIORITY_BELOW_NORMAL);
                    CloseHandle(th);
                    s_workers++;
                }
            }
        }
        j->key = key;
        j->path = s->path;
        if (s_todo_tail)
            s_todo_tail->next = j;
        else
            s_todo = j;
        s_todo_tail = j;
        s->state = SLOT_QUEUED;
        queued = 1;
        WakeConditionVariable(&s_q_cv);
    }
    ReleaseSRWLockExclusive(&s_q_lock);
    return queued;
}

int tex_pack_poll(uint64_t *key, uint32_t **pix, uint32_t *w, uint32_t *h)
{
    Job *j;
    Slot *s;

    AcquireSRWLockExclusive(&s_q_lock);
    if ((j = s_done) != NULL) {
        s_done = j->next;
        if (!s_done)
            s_done_tail = NULL;
        if ((s = table_find(&s_pack, j->key)) != NULL)
            s->state = j->pix ? SLOT_IDLE : SLOT_FAILED;
    }
    ReleaseSRWLockExclusive(&s_q_lock);
    if (!j)
        return 0;
    s = table_find(&s_pack, j->key);
    if (s && !s->logged) {
        if (j->pix)
            fprintf(stderr, "  [TEXPACK] %016llX -> %s (%ux%u)\n",
                    (unsigned long long)j->key, s->path, j->w, j->h);
        else
            fprintf(stderr, "  [TEXPACK] %s: could not read\n", s->path);
        s->logged = 1;
    }
    *key = j->key;
    *pix = j->pix;
    *w = j->w;
    *h = j->h;
    free(j);
    return 1;
}
