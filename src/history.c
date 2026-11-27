/* Editable screenshot history.
 *
 * A record is a small, versioned binary file: the unannotated selection, its screen
 * position, every annotation and the undo/redo operations. It is deliberately not a
 * PNG: reopening a flattened picture would lose arrows, text, mosaic and undo history.
 *
 * Only ACT_COPY (Enter, Ctrl+C or the check button) creates a record. Browsing pastes
 * the old selection over the current desktop at its old screen coordinates. Before the
 * first paste, the covered desktop pixels are kept, so moving between records never
 * leaves the previous picture behind. DXGI tiles are mapped read-only; history therefore
 * keeps one writable CPU copy per monitor until browsing ends, and uploads touched tiles. */
#include "history.h"
#include "image.h"
#include "lang.h"
#include "ocr.h"
#include "ov_layout.inc"
#include "shot.h"
#include "snap.h"
#include <shlobj.h>

#define HISTORY_LIMIT 50
#define HISTORY_BYTES (512ull * 1024 * 1024)
#define HISTORY_FILE_MAX (128ull * 1024 * 1024)
#define HISTORY_VERSION 1
#define HISTORY_ANN_MAX 100000
#define HISTORY_POINT_MAX 8000000
#define HISTORY_TEXT_MAX TEXT_MAX

extern uint8_t O[];
#define STATE(type, offset) (*(type *)(O + (offset)))
void annos_reset(void);
void canvas_free(void);
void canvas_rebuild(void);
void text_end(bool keep);
void update_scale(void);
void refresh(void);
bool pr_tile_cpu(int i, const Tile *t);

typedef struct {
    int tool, color, size;
    POINT *pt;
    int npt, cap;
    WCHAR *text;
    int ntext, num;
} Anno;
_Static_assert(sizeof(Anno) == AN_BYTES, "history Anno layout");

typedef struct {
    int kind, idx;
    Anno a;
} Op;
_Static_assert(sizeof(Op) == OPR_BYTES, "history Op layout");

#pragma pack(push, 1)
typedef struct {
    char magic[8];
    uint32_t version;
    int32_t w, h;             /* pixels in the original selection */
    int32_t x, y;             /* its top-left in virtual-screen coordinates */
    int32_t vx, vy;           /* the virtual-screen origin annotations were made against */
    int32_t tool, color, size;
    int32_t nann, nops, nops_all;
    SYSTEMTIME made;
    uint32_t reserved[8];
} DiskHead;

typedef struct {
    int32_t tool, color, size, num;
    int32_t npt, ntext;
} DiskAnno;

#pragma pack(pop)

_Static_assert(sizeof(DiskHead) == 108, "history header layout");
_Static_assert(sizeof(DiskAnno) == 24, "history record layout");

typedef struct {
    WCHAR path[MAX_PATH];
    uint64_t size;
} Item;

typedef struct {
    Img im;
    DiskHead head;
    Anno *ann;
    Op *ops;
} Loaded;

typedef struct {
    HANDLE file;
    uint64_t left;
    bool ok;
} Reader;

/* Set by the comma/period key-down handler so its following WM_CHAR does not
 * browse a second time. The next key-down clears it if no character was produced. */
uint8_t history_char_pending;

static struct {
    bool work, browsing;
    const uint8_t *original[SHOT_MAX_TILES];
    int original_pitch[SHOT_MAX_TILES];
    uint8_t *pixels[SHOT_MAX_TILES];
    bool touched[SHOT_MAX_TILES];
    RECT patch_rc;
    uint32_t *patch;
    WCHAR current[MAX_PATH];
} H;

/* ---- files and bounded reads ------------------------------------------------------ */

static bool write_all(HANDLE f, const void *p, size_t n)
{
    const uint8_t *b = p;
    while (n) {
        DWORD part = n > 1 << 20 ? 1 << 20 : (DWORD)n, done = 0;
        if (!WriteFile(f, b, part, &done, NULL) || !done)
            return false;
        b += done;
        n -= done;
    }
    return true;
}

static bool read_all(Reader *r, void *p, size_t n)
{
    uint8_t *b = p;
    if (!r->ok || n > r->left)
        return r->ok = false;
    while (n) {
        DWORD part = n > 1 << 20 ? 1 << 20 : (DWORD)n, done = 0;
        if (!ReadFile(r->file, b, part, &done, NULL) || !done)
            return r->ok = false;
        b += done;
        n -= done;
        r->left -= done;
    }
    return true;
}

static bool ensure_dir(const WCHAR *path)
{
    if (CreateDirectoryW(path, NULL))
        return true;
    DWORD attr = GetFileAttributesW(path);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
}

static bool history_dir(WCHAR *out)
{
    DWORD got = GetEnvironmentVariableW(L"LOCALAPPDATA", out, MAX_PATH);
    bool ok = got > 0 && got < MAX_PATH;
    if (!ok) {
        typedef HRESULT(WINAPI *PFN_SHGetFolderPathW)(HWND, int, HANDLE, DWORD, LPWSTR);
        HMODULE shell = LoadLibraryW(L"shell32.dll");
        PFN_SHGetFolderPathW get = shell ? (PFN_SHGetFolderPathW)(void *)GetProcAddress(shell, "SHGetFolderPathW") : NULL;
        ok = get && SUCCEEDED(get(NULL, 0x1C /* CSIDL_LOCAL_APPDATA */, NULL, 0, out));
    }
    int n = ok ? lstrlenW(out) : 0;
    if (ok && n + 64 >= MAX_PATH)
        ok = false;
    if (ok)
        ok = ensure_dir(out) && wsprintfW(out + n, L"\\sniplite") > 0 && ensure_dir(out);
    n = ok ? lstrlenW(out) : 0;
    if (ok)
        ok = wsprintfW(out + n, L"\\history") > 0 && ensure_dir(out);
    return ok;
}

static int item_cmp(const void *a, const void *b)
{
    return CompareStringOrdinal(((const Item *)b)->path, -1, ((const Item *)a)->path, -1, FALSE);
}

/* Newest file name first. A corrupt or foreign file still counts for retention. */
static Item *scan(int *count, uint64_t *bytes)
{
    WCHAR dir[MAX_PATH], pattern[MAX_PATH];
    *count = 0;
    *bytes = 0;
    if (!history_dir(dir))
        return NULL;
    wsprintfW(pattern, L"%s\\*.sniph", dir);
    WIN32_FIND_DATAW fd;
    HANDLE find = FindFirstFileW(pattern, &fd);
    if (find == INVALID_HANDLE_VALUE)
        return NULL;
    Item *items = NULL;
    int cap = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            continue;
        if (*count == cap) {
            int next = cap ? cap * 2 : 64;
            Item *grown = mem_grow(items, (size_t)next * sizeof *items);
            if (!grown)
                break;
            items = grown;
            cap = next;
        }
        Item *it = &items[(*count)++];
        lstrcpynW(it->path, dir, MAX_PATH);
        int n = lstrlenW(it->path);
        if (n + 1 + lstrlenW(fd.cFileName) < MAX_PATH) {
            it->path[n++] = L'\\';
            lstrcpyW(it->path + n, fd.cFileName);
            it->size = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
            *bytes += it->size;
        } else {
            (*count)--;
        }
    } while (FindNextFileW(find, &fd));
    FindClose(find);
    /* insertion sort: there are at most HISTORY_LIMIT in normal use, and no CRT is linked */
    for (int i = 1; i < *count; i++) {
        Item v = items[i];
        int j = i;
        while (j && item_cmp(&v, &items[j - 1]) < 0)
            items[j] = items[j - 1], j--;
        items[j] = v;
    }
    return items;
}

static void anno_free(Anno *a)
{
    mem_free(a->pt);
    mem_free(a->text);
    memset(a, 0, sizeof *a);
}

static void ops_free(Op *ops, int n)
{
    for (int i = 0; i < n; i++)
        anno_free(&ops[i].a);
    mem_free(ops);
}

static void loaded_free(Loaded *l)
{
    img_destroy(&l->im);
    if (l->ann)
        for (int i = 0; i < l->head.nann; i++)
            anno_free(&l->ann[i]);
    mem_free(l->ann);
    if (l->ops)
        ops_free(l->ops, l->head.nops_all);
    memset(l, 0, sizeof *l);
}

static bool write_anno(HANDLE f, const Anno *a)
{
    DiskAnno d = {a->tool, a->color, a->size, a->num, a->npt, a->ntext};
    if (a->npt < 0 || a->npt > HISTORY_POINT_MAX || a->ntext < 0 || a->ntext > HISTORY_TEXT_MAX ||
        (a->npt && !a->pt) || (a->ntext && !a->text))
        return false;
    return write_all(f, &d, sizeof d) && write_all(f, a->pt, (size_t)a->npt * sizeof(POINT)) &&
           write_all(f, a->text, (size_t)a->ntext * sizeof(WCHAR));
}

static bool read_anno(Reader *r, Anno *a, bool in_list)
{
    DiskAnno d;
    if (!read_all(r, &d, sizeof d))
        return false;
    uint64_t points = (uint64_t)d.npt * sizeof(POINT), text = (uint64_t)d.ntext * sizeof(WCHAR);
    if (d.npt < 0 || d.npt > HISTORY_POINT_MAX || d.ntext < 0 || d.ntext > HISTORY_TEXT_MAX || d.size < 0 ||
        (in_list && (d.tool < T_RECT || d.tool > T_LAST)) || (!in_list && d.tool && (d.tool < T_RECT || d.tool > T_LAST)) ||
        d.num < 0 || (!d.tool && (d.npt || d.ntext || d.num)) || points > r->left || text > r->left - points)
        return r->ok = false;
    a->tool = d.tool;
    a->color = d.color;
    a->size = d.size;
    a->num = d.num;
    a->npt = a->cap = d.npt;
    a->ntext = d.ntext;
    if (d.npt) {
        a->pt = mem_alloc((size_t)d.npt * sizeof(POINT));
        if (!a->pt || !read_all(r, a->pt, (size_t)d.npt * sizeof(POINT)))
            return false;
        for (int i = 0; i < d.npt; i++)
            if ((int64_t)a->pt[i].x < -1000000 || a->pt[i].x > 1000000 || (int64_t)a->pt[i].y < -1000000 ||
                a->pt[i].y > 1000000)
                return r->ok = false;
    }
    if (d.ntext) {
        a->text = mem_alloc(((size_t)d.ntext + 1) * sizeof(WCHAR));
        if (!a->text || !read_all(r, a->text, (size_t)d.ntext * sizeof(WCHAR)))
            return false;
        a->text[d.ntext] = 0;
    }
    return true;
}

static bool record_read(const WCHAR *path, Loaded *l)
{
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER size;
    Reader r = {f, 0, GetFileSizeEx(f, &size) && size.QuadPart >= (LONGLONG)sizeof(DiskHead) &&
                                  size.QuadPart <= (LONGLONG)HISTORY_FILE_MAX};
    r.left = r.ok ? (uint64_t)size.QuadPart : 0;
    bool ok = r.ok && read_all(&r, &l->head, sizeof l->head) && !memcmp(l->head.magic, "SNIPH001", 8) &&
              l->head.version == HISTORY_VERSION && l->head.w > 0 && l->head.h > 0 &&
              (uint64_t)l->head.w * l->head.h * 4 <= HISTORY_FILE_MAX && l->head.x >= -1000000 &&
              l->head.x <= 1000000 && l->head.y >= -1000000 && l->head.y <= 1000000 && l->head.tool >= T_NONE &&
              l->head.tool <= T_LAST && l->head.size >= 0 && l->head.nann >= 0 && l->head.nann <= HISTORY_ANN_MAX &&
              l->head.nops >= 0 && l->head.nops <= HISTORY_ANN_MAX && l->head.nops_all >= l->head.nops &&
              l->head.nops_all <= HISTORY_ANN_MAX;
    if (ok)
        ok = img_create(&l->im, l->head.w, l->head.h) && read_all(&r, l->im.px, (size_t)l->head.w * l->head.h * 4);
    if (ok && l->head.nann) {
        l->ann = mem_alloc((size_t)l->head.nann * sizeof(Anno));
        ok = l->ann != NULL;
    }
    for (int i = 0; ok && i < l->head.nann; i++)
        ok = read_anno(&r, &l->ann[i], true);
    if (ok && l->head.nops_all) {
        l->ops = mem_alloc((size_t)l->head.nops_all * sizeof(Op));
        ok = l->ops != NULL;
    }
    for (int i = 0; ok && i < l->head.nops_all; i++) {
        int32_t kind_idx[2] = {0};
        ok = read_all(&r, kind_idx, sizeof kind_idx) && kind_idx[0] >= OP_ADD && kind_idx[0] <= OP_BACK &&
             kind_idx[1] >= 0 && kind_idx[1] <= l->head.nann;
        if (ok)
            ok = read_anno(&r, &l->ops[i].a, false);
        l->ops[i].kind = kind_idx[0];
        l->ops[i].idx = kind_idx[1];
    }
    if (ok)
        ok = r.ok && r.left == 0;
    CloseHandle(f);
    if (!ok)
        loaded_free(l);
    return ok;
}

static bool new_path(WCHAR *path)
{
    WCHAR dir[MAX_PATH];
    if (!history_dir(dir))
        return false;
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t stamp = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    for (int i = 0; i < 100; i++) {
        wsprintfW(path, L"%s\\%016I64x.sniph", dir, stamp + i);
        if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES)
            return true;
    }
    return false;
}

static void retain(const WCHAR *keep)
{
    int n;
    uint64_t bytes;
    Item *items = scan(&n, &bytes);
    if (!items)
        return;
    for (int i = n - 1; i >= 0 && (n > HISTORY_LIMIT || bytes > HISTORY_BYTES); i--) {
        if (!lstrcmpiW(items[i].path, keep))
            continue;
        if (DeleteFileW(items[i].path)) {
            bytes -= items[i].size;
            n--;
        }
    }
    mem_free(items);
}

/* ---- writable screen and the small desktop patch under a history picture ---------- */

static bool work_enable(void)
{
    if (H.work)
        return true;
    Shot *sh = (Shot *)(O + OV_SHOT);
    shot_map(sh);
    int ntile = sh->ntile;
    if (ntile < 0 || ntile > SHOT_MAX_TILES)
        return false;
    for (int i = 0; i < ntile; i++) {
        Tile *t = &sh->tile[i];
        int w = t->rc.right - t->rc.left, h = t->rc.bottom - t->rc.top;
        if (w <= 0 || h <= 0 || w > 32767 || h > 32767 || (uint64_t)w * h * 4 > HISTORY_FILE_MAX ||
            (t->bits && t->pitch < w * 4))
            return false;
        H.original[i] = t->bits;
        H.original_pitch[i] = t->pitch;
        H.pixels[i] = mem_alloc((size_t)w * h * 4);
        if (!H.pixels[i])
            goto fail;
        for (int y = 0; y < h; y++)
            if (t->bits)
                memcpy(H.pixels[i] + (size_t)y * w * 4, t->bits + (size_t)y * t->pitch, (size_t)w * 4);
    }
    for (int i = 0; i < ntile; i++) {
        Tile *t = &sh->tile[i];
        t->bits = H.pixels[i];
        t->pitch = (t->rc.right - t->rc.left) * 4;
    }
    H.work = true;
    return true;
fail:
    for (int i = 0; i < ntile; i++) {
        mem_free(H.pixels[i]);
        H.pixels[i] = NULL;
        H.original[i] = NULL;
    }
    return false;
}

static void upload(void)
{
    if (!STATE(uint8_t, OV_DC))
        return;
    Shot *sh = (Shot *)(O + OV_SHOT);
    for (int i = 0; i < sh->ntile; i++)
        if (H.touched[i]) {
            pr_tile_cpu(i, &sh->tile[i]);
            H.touched[i] = false;
        }
}

static void work_release(bool restore_screen)
{
    if (H.work) {
        Shot *sh = (Shot *)(O + OV_SHOT);
        if (restore_screen && STATE(uint8_t, OV_DC)) {
            for (int i = 0; i < sh->ntile; i++) {
                sh->tile[i].bits = H.original[i];
                sh->tile[i].pitch = H.original_pitch[i];
                if (sh->tile[i].bits)
                    pr_tile_cpu(i, &sh->tile[i]);
            }
        }
        for (int i = 0; i < sh->ntile; i++) {
            sh->tile[i].bits = H.original[i];
            sh->tile[i].pitch = H.original_pitch[i];
            mem_free(H.pixels[i]);
            H.pixels[i] = NULL;
            H.original[i] = NULL;
        }
    }
    mem_free(H.patch);
    memset(&H, 0, sizeof H);
}

/* dst is in client coordinates; src is a top-down, tightly packed image. */
static void screen_write(RECT dst, const uint32_t *src, int w, int h)
{
    Shot *sh = (Shot *)(O + OV_SHOT);
    RECT client = {0, 0, sh->vw, sh->vh};
    RECT at = rect_isect(dst, client);
    if (rect_empty(&at) || !src)
        return;
    for (int i = 0; i < sh->ntile; i++) {
        Tile *t = &sh->tile[i];
        RECT r = rect_isect(at, t->rc);
        if (rect_empty(&r))
            continue;
        H.touched[i] = true;
        int sx = r.left - dst.left, sy = r.top - dst.top;
        if (sx < 0 || sy < 0 || sx + r.right - r.left > w || sy + r.bottom - r.top > h || !t->bits)
            continue;
        for (int y = r.top; y < r.bottom; y++) {
            const uint32_t *from = src + (size_t)(sy + y - r.top) * w + sx;
            uint32_t *to = (uint32_t *)(t->bits + (size_t)(y - t->rc.top) * t->pitch) + r.left - t->rc.left;
            memcpy(to, from, (size_t)(r.right - r.left) * 4);
        }
    }
}

/* ---- saving ----------------------------------------------------------------------- */

void history_capture(void)
{
    RECT *sel = (RECT *)(O + OV_SEL);
    Shot *sh = (Shot *)(O + OV_SHOT);
    int w = sel->right - sel->left, h = sel->bottom - sel->top;
    int nann = STATE(int, OV_NANN), nops = STATE(int, OV_NOPS), nops_all = STATE(int, OV_NOPS_ALL);
    if (STATE(int, OV_PHASE) != PH_EDIT || w <= 0 || h <= 0 || nann < 0 || nann > HISTORY_ANN_MAX || nops < 0 ||
        nops_all < nops || nops_all > HISTORY_ANN_MAX || (uint64_t)w * h * 4 > HISTORY_FILE_MAX)
        return;
    const Anno *ann = (const Anno *)STATE(Anno *, OV_ANN);
    const Op *ops = (const Op *)STATE(Op *, OV_OPS);
    uint64_t bytes = sizeof(DiskHead) + (uint64_t)w * h * 4;
    for (int i = 0; i < nann; i++) {
        if (ann[i].npt < 0 || ann[i].npt > HISTORY_POINT_MAX || ann[i].ntext < 0 || ann[i].ntext > HISTORY_TEXT_MAX)
            return;
        bytes += sizeof(DiskAnno) + (uint64_t)ann[i].npt * sizeof(POINT) + (uint64_t)ann[i].ntext * sizeof(WCHAR);
    }
    for (int i = 0; i < nops_all; i++) {
        if (ops[i].a.npt < 0 || ops[i].a.npt > HISTORY_POINT_MAX || ops[i].a.ntext < 0 ||
            ops[i].a.ntext > HISTORY_TEXT_MAX)
            return;
        bytes += 2 * sizeof(int32_t) + sizeof(DiskAnno) + (uint64_t)ops[i].a.npt * sizeof(POINT) +
                 (uint64_t)ops[i].a.ntext * sizeof(WCHAR);
    }
    if (bytes > HISTORY_FILE_MAX)
        return;
    Img im;
    if (!img_create(&im, w, h)) {
        notice_corner(T(HISTORY_SAVE_FAILED), NULL, (POINT){sh->vx + sel->left, sh->vy + sel->top}, 3000);
        return;
    }
    shot_copy(sh, *sel, im.px, w);
    WCHAR path[MAX_PATH], tmp[MAX_PATH];
    if (!H.current[0] && !new_path(path)) {
        img_destroy(&im);
        notice_corner(T(HISTORY_SAVE_FAILED), NULL, (POINT){sh->vx + sel->left, sh->vy + sel->top}, 3000);
        return;
    }
    if (H.current[0])
        lstrcpyW(path, H.current);
    wsprintfW(tmp, L"%s.tmp", path);
    DiskHead head;
    memset(&head, 0, sizeof head);
    memcpy(head.magic, "SNIPH001", 8);
    head.version = HISTORY_VERSION;
    head.w = w;
    head.h = h;
    head.x = sh->vx + sel->left;
    head.y = sh->vy + sel->top;
    head.vx = sh->vx;
    head.vy = sh->vy;
    head.tool = STATE(int, OV_TOOL);
    head.color = STATE(int, OV_COLOR_IDX);
    head.size = STATE(int, OV_SIZE_IDX);
    head.nann = nann;
    head.nops = nops;
    head.nops_all = nops_all;
    GetLocalTime(&head.made);
    HANDLE f = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    bool ok = f != INVALID_HANDLE_VALUE && write_all(f, &head, sizeof head) && write_all(f, im.px, (size_t)w * h * 4);
    for (int i = 0; ok && i < nann; i++)
        ok = ann[i].ntext <= HISTORY_TEXT_MAX && write_anno(f, &ann[i]);
    for (int i = 0; ok && i < nops_all; i++) {
        int32_t kind_idx[2] = {ops[i].kind, ops[i].idx};
        ok = write_all(f, kind_idx, sizeof kind_idx) && write_anno(f, &ops[i].a);
    }
    if (f != INVALID_HANDLE_VALUE) {
        if (ok)
            ok = FlushFileBuffers(f);
        CloseHandle(f);
    }
    if (ok)
        ok = MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    if (!ok) {
        DeleteFileW(tmp);
        notice_corner(T(HISTORY_SAVE_FAILED), NULL, (POINT){sh->vx + sel->left, sh->vy + sel->top}, 3000);
    } else {
        lstrcpyW(H.current, path);
        retain(path);
    }
    img_destroy(&im);
}

/* ---- browsing --------------------------------------------------------------------- */

static void history_notice(const WCHAR *line, const WCHAR *more, POINT at)
{
    notice_corner(line, more, at, 3000);
}

void history_browse(int direction)
{
    if (!STATE(uint8_t, OV_ACTIVE) || STATE(int, OV_DRAG) != DR_NONE || STATE(uint8_t, OV_LDOWN) ||
        STATE(uint8_t, OV_TE_ON))
        return;
    int count;
    uint64_t bytes;
    Item *items = scan(&count, &bytes);
    POINT at = {0, 0};
    GetCursorPos(&at);
    if (!items || count <= 0) {
        history_notice(T(HISTORY_EMPTY), NULL, at);
        mem_free(items);
        return;
    }
    int index = direction > 0 ? 0 : count - 1;
    if (H.browsing) {
        for (int i = 0; i < count; i++)
            if (!lstrcmpiW(items[i].path, H.current)) {
                index = (i - direction + count) % count; /* < is newer: towards index zero */
                break;
            }
    }
    Loaded l;
    memset(&l, 0, sizeof l);
    if (!record_read(items[index].path, &l)) {
        history_notice(T(HISTORY_BAD), NULL, at);
        mem_free(items);
        return;
    }
    if (!work_enable()) {
        loaded_free(&l);
        MessageBeep(MB_ICONWARNING);
        mem_free(items);
        return;
    }
    Shot *sh = (Shot *)(O + OV_SHOT);
    RECT client = {0, 0, sh->vw, sh->vh};
    RECT dst = {l.head.x - sh->vx, l.head.y - sh->vy, l.head.x - sh->vx + l.head.w, l.head.y - sh->vy + l.head.h};
    RECT visible = rect_isect(dst, client);
    if (rect_empty(&visible)) {
        /* A changed monitor layout must not make a record impossible to edit. */
        dst.left = CLAMPI(dst.left, 0, MAXI(0, sh->vw - 1));
        dst.top = CLAMPI(dst.top, 0, MAXI(0, sh->vh - 1));
        visible = rect_isect(dst, client);
    }
    int pw = visible.right - visible.left, ph = visible.bottom - visible.top;
    uint32_t *next_patch = pw > 0 && ph > 0 ? mem_alloc((size_t)pw * ph * 4) : NULL;
    if (pw > 0 && ph > 0 && !next_patch) {
        loaded_free(&l);
        mem_free(items);
        MessageBeep(MB_ICONWARNING);
        return;
    }
    if (H.patch)
        screen_write(H.patch_rc, H.patch, H.patch_rc.right - H.patch_rc.left, H.patch_rc.bottom - H.patch_rc.top);
    mem_free(H.patch);
    H.patch = next_patch;
    if (H.patch) {
        shot_copy(sh, visible, H.patch, pw);
        H.patch_rc = visible;
    }
    screen_write(dst, l.im.px, l.im.w, l.im.h);
    upload();

    /* Keep annotations registered to the same desktop point even if the virtual-screen
     * origin changed (for example after disconnecting a monitor on the left). */
    for (int i = 0; i < l.head.nann; i++)
        for (int p = 0; p < l.ann[i].npt; p++) {
            l.ann[i].pt[p].x += l.head.vx - sh->vx;
            l.ann[i].pt[p].y += l.head.vy - sh->vy;
        }
    for (int i = 0; i < l.head.nops_all; i++)
        for (int p = 0; p < l.ops[i].a.npt; p++) {
            l.ops[i].a.pt[p].x += l.head.vx - sh->vx;
            l.ops[i].a.pt[p].y += l.head.vy - sh->vy;
        }

    if (snap_active())
        snap_end();
    ocr_hide();
    text_end(1);
    annos_reset();
    mem_free(STATE(Anno *, OV_ANN));
    mem_free(STATE(Op *, OV_OPS));
    canvas_free();
    STATE(Anno *, OV_ANN) = l.ann;
    STATE(int, OV_NANN) = l.head.nann;
    STATE(int, OV_ANN_CAP) = l.head.nann;
    STATE(Op *, OV_OPS) = l.ops;
    STATE(int, OV_NOPS) = l.head.nops;
    STATE(int, OV_NOPS_ALL) = l.head.nops_all;
    STATE(int, OV_OPS_CAP) = l.head.nops_all;
    l.ann = NULL;
    l.ops = NULL;

    STATE(int, OV_PHASE) = PH_EDIT;
    memcpy(O + OV_SEL, &visible, sizeof visible);
    memcpy(O + OV_SEL0, &visible, sizeof visible);
    STATE(int, OV_TOOL) = l.head.tool;
    STATE(int, OV_COLOR_IDX) = l.head.color;
    STATE(int, OV_SIZE_IDX) = l.head.size;
    STATE(int, OV_DRAG) = DR_NONE;
    STATE(int, OV_BTN_DOWN) = 0;
    STATE(int, OV_PICK) = -1;
    STATE(uint8_t, OV_HAS_ACT) = 0;
    STATE(uint8_t, OV_NUDGING) = 0;
    STATE(uint16_t, OV_LDOWN) = 0;
    STATE(uint32_t, OV_HOVER) = 0; /* hover and tip */
    POINT cur = {(visible.left + visible.right) / 2, (visible.top + visible.bottom) / 2};
    memcpy(O + OV_CUR, &cur, sizeof cur);
    SetCursorPos(sh->vx + cur.x, sh->vy + cur.y);
    update_scale();
    canvas_rebuild();
    refresh();

    H.browsing = true;
    lstrcpyW(H.current, items[index].path);
    WCHAR line[96], more[96];
    wsprintfW(line, T(HISTORY_LABEL), index + 1, count);
    wsprintfW(more, L"%04u-%02u-%02u %02u:%02u:%02u  %d x %d", l.head.made.wYear, l.head.made.wMonth,
              l.head.made.wDay, l.head.made.wHour, l.head.made.wMinute, l.head.made.wSecond, l.head.w, l.head.h);
    history_notice(line, more, (POINT){sh->vx + cur.x, sh->vy + cur.y});
    loaded_free(&l);
    mem_free(items);
}

void history_leave(void)
{
    history_char_pending = 0;
    work_release(true);
}

void history_cancel(void)
{
    history_char_pending = 0;
    work_release(false);
}
