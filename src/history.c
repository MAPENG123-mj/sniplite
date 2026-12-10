/* Saved-capture history.
 *
 * Every capture that is copied or pinned is also written to a PNG in a "history"
 * folder beside the program. The tray menu lists the newest files so a picture
 * pinned on the desktop can be brought back after an accidental exit. The folder
 * is bounded: saving past HISTORY_LIMIT removes the oldest files.
 *
 * Files are named yyyyMMdd_HHmmss_mmm.png. The fields are fixed-width, so the
 * alphabetical order of the names is their chronological order and no sort is
 * needed: the newest file is the last name found by FindFirstFile/FindNextFile
 * with the largest comparison, and listing simply walks them backwards.
 */
#include "common.h"
#include "history.h"
#include "image.h"
#include "pin.h"

void history_dir(WCHAR *out, int cap)
{
    WCHAR exe[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(NULL, exe, COUNTOF(exe));
    if (!n || n >= COUNTOF(exe)) {
        out[0] = 0;
        return;
    }
    WCHAR *slash = wcsrchr(exe, L'\\');
    if (slash)
        slash[1] = 0;
    else
        exe[0] = 0;
    lstrcpynW(out, exe, cap);
    int len = lstrlenW(out);
    if (len > 0 && out[len - 1] != L'\\' && len + 8 < cap)
        lstrcatW(out, L"\\");
    if (len + 8 < cap)
        lstrcatW(out, L"history");
}

/* Zero-padded local time as yyyyMMdd_HHmmss_mmm. */
static void stamp(WCHAR *out, int cap)
{
    SYSTEMTIME t;
    GetLocalTime(&t);
    wsprintfW(out, L"%04d%02d%02d_%02d%02d%02d_%03d", t.wYear, t.wMonth, t.wDay,
              t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
}

/* Remove the oldest files past the limit. Names are fixed-width stamps, so sort
 * by name first: the file system's enumeration order is not guaranteed. */
static void trim(WCHAR *dir, const WCHAR *newest)
{
    WIN32_FIND_DATAW fd;
    WCHAR pattern[MAX_PATH * 2 + 8];
    lstrcpynW(pattern, dir, COUNTOF(pattern));
    int n = lstrlenW(pattern);
    if (n && pattern[n - 1] != L'\\')
        lstrcatW(pattern, L"\\");
    lstrcatW(pattern, L"*.png");
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return;
    WCHAR names[HISTORY_LIMIT + 16][64];
    int total = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            continue;
        if (total >= (int)COUNTOF(names))
            break;
        lstrcpynW(names[total], fd.cFileName, 64);
        total++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);

    if (total <= HISTORY_LIMIT)
        return;
    for (int i = 1; i < total; i++) {
        WCHAR key[64];
        lstrcpyW(key, names[i]);
        int j = i - 1;
        while (j >= 0 && lstrcmpW(names[j], key) > 0) {
            lstrcpyW(names[j + 1], names[j]);
            j--;
        }
        lstrcpyW(names[j + 1], key);
    }
    int remove_count = total - HISTORY_LIMIT;
    WCHAR path[MAX_PATH * 2 + 64];
    int m = lstrlenW(dir);
    lstrcpynW(path, dir, COUNTOF(path));
    if (m && path[m - 1] != L'\\')
        lstrcatW(path, L"\\");
    int prefix = lstrlenW(path);
    for (int i = 0; i < total && remove_count > 0; i++) { /* oldest first */
        lstrcpyW(path + prefix, names[i]);
        if (newest && !lstrcmpW(path, newest))
            continue;
        if (DeleteFileW(path))
            remove_count--;
    }
}

void history_save(const uint32_t *px, int w, int h)
{
    if (!px || w <= 0 || h <= 0 || (int64_t)w * h > (1 << 28))
        return;
    WCHAR dir[MAX_PATH * 2];
    history_dir(dir, COUNTOF(dir));
    if (!dir[0])
        return;
    CreateDirectoryW(dir, NULL); /* ignore: image_save reports a real failure */
    WCHAR name[64], path[MAX_PATH * 2 + 80];
    stamp(name, COUNTOF(name));
    int n = lstrlenW(dir);
    wsprintfW(path, L"%s%s%s.png", dir, n && dir[n - 1] == L'\\' ? L"" : L"\\", name);
    if (image_save(path, px, w, w, h))
        trim(dir, path);
}

int history_list(WCHAR **paths, int cap)
{
    if (!paths || cap <= 0)
        return 0;
    WCHAR dir[MAX_PATH * 2];
    history_dir(dir, COUNTOF(dir));
    if (!dir[0])
        return 0;
    WCHAR pattern[MAX_PATH * 2 + 8];
    lstrcpynW(pattern, dir, COUNTOF(pattern));
    int n = lstrlenW(pattern);
    if (n && pattern[n - 1] != L'\\')
        lstrcatW(pattern, L"\\");
    lstrcatW(pattern, L"*.png");
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return 0;

    /* Fixed-width stamp names sort chronologically. Keep every name (the folder
     * is trimmed to HISTORY_LIMIT), sort ascending, then take the last cap. */
    WCHAR names[HISTORY_LIMIT + 8][64];
    int total = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            continue;
        if (total >= (int)COUNTOF(names))
            break;
        lstrcpynW(names[total], fd.cFileName, 64);
        total++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);

    for (int i = 1; i < total; i++) {
        WCHAR key[64];
        lstrcpyW(key, names[i]);
        int j = i - 1;
        while (j >= 0 && lstrcmpW(names[j], key) > 0) {
            lstrcpyW(names[j + 1], names[j]);
            j--;
        }
        lstrcpyW(names[j + 1], key);
    }

    int count = total < cap ? total : cap;
    int m = lstrlenW(dir), made = 0;
    for (int i = 0; i < count; i++) {
        int src = total - 1 - i; /* newest first */
        WCHAR *full = mem_alloc((size_t)(m + lstrlenW(names[src]) + 4) * sizeof *full);
        if (!full)
            break;
        wsprintfW(full, L"%s%s%s", dir, m && dir[m - 1] == L'\\' ? L"" : L"\\", names[src]);
        paths[made++] = full;
    }
    return made;
}

void history_list_free(WCHAR **paths, int count)
{
    if (!paths)
        return;
    for (int i = 0; i < count; i++)
        mem_free(paths[i]);
    mem_free(paths);
}

bool history_restore(const WCHAR *path)
{
    Img img = {0};
    if (!image_load(path, &img))
        return false;
    POINT at;
    GetCursorPos(&at);
    bool ok = pin_add(&img, at.x, at.y, true); /* takes ownership on success */
    if (!ok)
        img_destroy(&img);
    return ok;
}
