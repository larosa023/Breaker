// Breaker - the storage cleaner (System > Clean up)
//
// Each kind of leftover (temp files, update downloads, shader caches...) is measured in the background
// and shown with its size. Nothing is deleted until the user presses Clean. Cleaning goes through
// ApplyChanges() as "clean:<kind>" = "1", so kinds that live in Windows' own folders are handed to the
// elevated helper in one prompt, exactly like a setting that needs administrator rights. Deleting
// can't be undone, so these ids are left out of the undo history, snapshots and the watchdog.
//
// Safety rules for every walk:
//   * reparse points (junctions, symbolic links) are never followed; deleting one removes the link only
//   * the folder a kind points at is emptied, never removed (except Windows.old and the upgrade folders)
//   * temp folders keep anything created or changed in the last 24 hours, in case it's still in use
//   * files that are in use are skipped, not forced
#include "pages.h"
#include "config.h"
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <algorithm>
#include <map>
#include <mutex>

namespace {
enum Where { User, Admin };

struct Kind {
    const wchar_t* id;
    const wchar_t* name;
    const wchar_t* desc;
    Where where;
    bool onByDefault;
    int minAgeHours;              // 0 = everything; otherwise keep files newer than this
    const wchar_t* paths;         // folders, separated by "|"; environment variables are expanded
    const wchar_t* pattern;       // only these files, at the top level (nullptr = everything, recursively)
    bool removeRoot;              // the folder itself goes too (Windows.old)
};

const Kind kKinds[] = {
    {L"temp", L"Temporary files", L"Files apps left behind in your temp folder. Anything from the last day is kept, in case it's still being used.",
     User, true, 24, L"%TEMP%", nullptr, false},
    {L"wintemp", L"Windows temporary files", L"Windows' own temp folder. Anything from the last day is kept.",
     Admin, true, 24, L"%SystemRoot%\\Temp", nullptr, false},
    {L"update", L"Windows Update leftovers", L"Update files Windows downloaded and already installed. It downloads them again if it ever needs them. Anything from the last day is kept, in case an update is in progress.",
     Admin, true, 24, L"%SystemRoot%\\SoftwareDistribution\\Download", nullptr, false},
    {L"delivery", L"Delivery Optimization cache", L"Pieces of updates Windows keeps to share with other PCs.",
     Admin, true, 0, L"%SystemRoot%\\ServiceProfiles\\NetworkService\\AppData\\Local\\Microsoft\\Windows\\DeliveryOptimization\\Cache", nullptr, false},
    {L"thumbs", L"Thumbnail cache", L"Picture and video previews File Explorer saved. It makes new ones as you browse.",
     User, true, 0, L"%LOCALAPPDATA%\\Microsoft\\Windows\\Explorer", L"thumbcache_*.db", false},
    {L"dumps", L"Crash dumps and error reports", L"Memory dumps and reports apps saved when they crashed.",
     User, true, 0, L"%LOCALAPPDATA%\\CrashDumps|%LOCALAPPDATA%\\Microsoft\\Windows\\WER\\ReportArchive|%LOCALAPPDATA%\\Microsoft\\Windows\\WER\\ReportQueue", nullptr, false},
    {L"sysdumps", L"Windows crash dumps and error reports", L"Memory dumps from blue screens, and error reports Windows has already handled.",
     Admin, true, 0, L"%SystemRoot%\\Minidump|%ProgramData%\\Microsoft\\Windows\\WER\\ReportArchive|%ProgramData%\\Microsoft\\Windows\\WER\\ReportQueue|%SystemRoot%\\LiveKernelReports", nullptr, false},
    {L"shaders", L"Shader caches", L"Compiled graphics shaders that games and your graphics driver keep. They're rebuilt as you play, so games can stutter for a few minutes after cleaning.",
     User, false, 0,
     L"%LOCALAPPDATA%\\D3DSCache|%LOCALAPPDATA%\\NVIDIA\\DXCache|%LOCALAPPDATA%\\NVIDIA\\GLCache|%LOCALAPPDATA%\\NVIDIA Corporation\\NV_Cache|"
     L"%USERPROFILE%\\AppData\\LocalLow\\NVIDIA\\PerDriverVersion\\DXCache|%USERPROFILE%\\AppData\\LocalLow\\NVIDIA\\PerDriverVersion\\GLCache|"
     L"%LOCALAPPDATA%\\AMD\\DxCache|%LOCALAPPDATA%\\AMD\\DxcCache|%LOCALAPPDATA%\\AMD\\GLCache|%LOCALAPPDATA%\\AMD\\VkCache|%LOCALAPPDATA%\\AMD\\OglCache|"
     L"%USERPROFILE%\\AppData\\LocalLow\\Intel\\ShaderCache|%LOCALAPPDATA%\\Intel\\ShaderCache",
     nullptr, false},
    {L"recycle", L"Recycle Bin", L"Everything you've deleted, on every drive.", User, false, 0, nullptr, nullptr, false},
    {L"winold", L"Previous version of Windows", L"Windows.old and the setup files from the last Windows upgrade. They let you go back to the previous version; after cleaning, you can't.",
     Admin, false, 0, L"%SystemDrive%\\Windows.old|%SystemDrive%\\$Windows.~BT|%SystemDrive%\\$Windows.~WS", nullptr, true},
};

struct Measure {
    uint64_t bytes = 0, files = 0;
    bool denied = false;          // part of it couldn't be read without administrator rights
    bool found = false;           // at least one of its folders exists
};

struct Scan {
    std::map<std::wstring, Measure> kinds;
    DWORD at = 0;
    bool valid = false;
};

std::mutex g_scanLock;
Scan g_scan;
}  // namespace

static const Kind* FindKind(const std::wstring& id) {
    for (auto& k : kKinds) if (id == k.id) return &k;
    return nullptr;
}

static std::wstring Bytes(uint64_t b) {
    const wchar_t* units[] = {L"bytes", L"KB", L"MB", L"GB", L"TB"};
    double v = (double)b;
    int u = 0;
    while (v >= 1024 && u < 4) { v /= 1024; ++u; }
    wchar_t buf[48];
    swprintf(buf, 48, (u == 0 || v >= 100) ? L"%.0f %ls" : L"%.1f %ls", v, units[u]);
    return buf;
}

static std::vector<std::wstring> KindPaths(const Kind& k) {
    std::vector<std::wstring> out;
    if (!k.paths) return out;
    for (auto& p : Split(k.paths, L"|")) {
        std::wstring path = ExpandEnv(p);
        // Never act on a path whose variable didn't expand, or on anything as short as a drive root
        if (path.find(L'%') != std::wstring::npos || path.size() < 8 || path[1] != L':') continue;
        while (!path.empty() && path.back() == L'\\') path.pop_back();
        out.push_back(path);
    }
    return out;
}

// ============================================================ walking folders
// Folders are listed through a handle opened with backup semantics, which also works in the elevated
// helper once it holds the backup privilege (Windows.old is full of folders only TrustedInstaller may read).
namespace {
struct Entry {
    std::wstring name;
    DWORD attr = 0;
    uint64_t size = 0;
    ULONGLONG newest = 0;         // the later of created and last changed, as a FILETIME value
};
}

static bool ListDir(const std::wstring& dir, std::vector<Entry>& out, bool& denied) {
    HANDLE h = CreateFileW(dir.c_str(), FILE_LIST_DIRECTORY | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        if (e == ERROR_ACCESS_DENIED) denied = true;
        return false;
    }
    std::vector<BYTE> buf(64 * 1024);
    FILE_INFO_BY_HANDLE_CLASS cls = FileFullDirectoryRestartInfo;
    while (GetFileInformationByHandleEx(h, cls, buf.data(), (DWORD)buf.size())) {
        cls = FileFullDirectoryInfo;
        BYTE* p = buf.data();
        for (;;) {
            auto* fi = (FILE_FULL_DIR_INFO*)p;
            std::wstring name(fi->FileName, fi->FileNameLength / sizeof(wchar_t));
            if (name != L"." && name != L"..") {
                Entry e;
                e.name = std::move(name);
                e.attr = fi->FileAttributes;
                e.size = (uint64_t)fi->AllocationSize.QuadPart;
                ULONGLONG created = (ULONGLONG)fi->CreationTime.QuadPart, written = (ULONGLONG)fi->LastWriteTime.QuadPart;
                e.newest = std::max(created, written);
                out.push_back(std::move(e));
            }
            if (!fi->NextEntryOffset) break;
            p += fi->NextEntryOffset;
        }
    }
    CloseHandle(h);
    return true;
}

static bool MatchesPattern(const std::wstring& name, const wchar_t* pattern) {
    return !pattern || PathMatchSpecW(name.c_str(), pattern);
}

static ULONGLONG Cutoff(int hours) {
    if (!hours) return ~0ULL;
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULONGLONG now = ((ULONGLONG)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return now - (ULONGLONG)hours * 3600ULL * 10000000ULL;
}

// Adds up what cleaning `dir` would remove (the same rules as CleanDir), without changing anything.
static void MeasureDir(const std::wstring& dir, const Kind& k, ULONGLONG cutoff, Measure& m, int depth) {
    std::vector<Entry> list;
    if (!ListDir(dir, list, m.denied) || depth > 64) return;
    for (auto& e : list) {
        bool isDir = (e.attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
        bool link = (e.attr & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
        if (k.pattern) {
            if (isDir || !MatchesPattern(e.name, k.pattern)) continue;
        } else if (isDir && !link) {
            MeasureDir(dir + L"\\" + e.name, k, cutoff, m, depth + 1);
            continue;
        }
        if (e.newest > cutoff || isDir) continue;
        m.bytes += e.size;
        ++m.files;
    }
}

static void EnablePrivilege(const wchar_t* name) {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) return;
    TOKEN_PRIVILEGES tp{};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    if (LookupPrivilegeValueW(nullptr, name, &tp.Privileges[0].Luid)) AdjustTokenPrivileges(tok, FALSE, &tp, 0, nullptr, nullptr);
    CloseHandle(tok);
}

// Deletes one file, folder or link. With the restore privilege (elevated helper) this works even on
// files only TrustedInstaller may change; read-only files are made writable first.
static bool DeleteOne(const std::wstring& path, DWORD attr) {
    DWORD flags = FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT;
    DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    HANDLE h = CreateFileW(path.c_str(), DELETE | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE, share, nullptr, OPEN_EXISTING, flags, nullptr);
    if (h == INVALID_HANDLE_VALUE) h = CreateFileW(path.c_str(), DELETE | SYNCHRONIZE, share, nullptr, OPEN_EXISTING, flags, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    if (attr & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_HIDDEN)) {
        FILE_BASIC_INFO bi{};
        bi.FileAttributes = (attr & FILE_ATTRIBUTE_DIRECTORY) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
        SetFileInformationByHandle(h, FileBasicInfo, &bi, sizeof(bi));
    }
    FILE_DISPOSITION_INFO di{};
    di.DeleteFile = TRUE;
    bool ok = SetFileInformationByHandle(h, FileDispositionInfo, &di, sizeof(di)) != FALSE;
    CloseHandle(h);
    return ok;
}

// Empties `dir` by the kind's rules. Returns true when everything it was meant to remove is gone.
static bool CleanDir(const std::wstring& dir, const Kind& k, ULONGLONG cutoff, int depth, int& skipped) {
    std::vector<Entry> list;
    bool denied = false;
    if (!ListDir(dir, list, denied)) { if (denied) ++skipped; return !denied; }
    if (depth > 64) return false;
    bool all = true;
    for (auto& e : list) {
        std::wstring path = dir + L"\\" + e.name;
        bool isDir = (e.attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
        bool link = (e.attr & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
        if (k.pattern) {
            if (isDir || !MatchesPattern(e.name, k.pattern)) continue;
        } else if (isDir && !link) {
            bool emptied = CleanDir(path, k, cutoff, depth + 1, skipped);
            // A folder goes once it's empty, unless it was itself made recently
            if (emptied && e.newest <= cutoff && DeleteOne(path, e.attr)) continue;
            all = false;
            continue;
        }
        if (e.newest > cutoff) { all = false; continue; }
        if (!DeleteOne(path, e.attr)) { ++skipped; all = false; }
    }
    return all;
}

// ============================================================ measuring
static Measure MeasureKind(const Kind& k) {
    Measure m;
    if (wcscmp(k.id, L"recycle") == 0) {
        SHQUERYRBINFO rb{sizeof(rb)};
        if (SUCCEEDED(SHQueryRecycleBinW(nullptr, &rb))) { m.bytes = (uint64_t)rb.i64Size; m.files = (uint64_t)rb.i64NumItems; m.found = true; }
        return m;
    }
    ULONGLONG cutoff = Cutoff(k.minAgeHours);
    for (auto& path : KindPaths(k)) {
        if (!FileExists(path)) continue;
        m.found = true;
        MeasureDir(path, k, cutoff, m, 0);
    }
    return m;
}

static void ScanAll(Scan& out) {
    for (auto& k : kKinds) out.kinds[k.id] = MeasureKind(k);
    out.at = GetTickCount();
    out.valid = true;
}

static void InvalidateScan() {
    std::lock_guard<std::mutex> lock(g_scanLock);
    g_scan.valid = false;
}

static uint64_t FreeSpaceAll() {
    uint64_t total = 0;
    DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (!(mask & (1u << i))) continue;
        wchar_t root[] = {wchar_t(L'A' + i), L':', L'\\', 0};
        if (GetDriveTypeW(root) != DRIVE_FIXED) continue;
        ULARGE_INTEGER freeBytes{};
        if (GetDiskFreeSpaceExW(root, &freeBytes, nullptr, nullptr)) total += freeBytes.QuadPart;
    }
    return total;
}

// ============================================================ the handler: clean:<kind> = "1"
static bool CleanRead(const std::wstring&, std::wstring& out) {
    out = L"0";
    return true;
}

static WriteResult CleanWrite(const std::wstring& id, const std::wstring& v, std::wstring& err) {
    const Kind* k = FindKind(id.substr(6));
    if (!k) { err = L"Unknown kind of file."; return W_FAIL; }
    if (v != L"1") return W_OK;
    if (k->where == Admin) {
        if (!IsElevated()) return W_DENIED;          // the engine hands this to the elevated helper
        EnablePrivilege(SE_BACKUP_NAME);
        EnablePrivilege(SE_RESTORE_NAME);
    }
    if (wcscmp(k->id, L"recycle") == 0) {
        HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        HRESULT r = SHEmptyRecycleBinW(nullptr, nullptr, SHERB_NOCONFIRMATION | SHERB_NOPROGRESSUI | SHERB_NOSOUND);
        if (SUCCEEDED(co)) CoUninitialize();
        // An empty bin reports an error too
        if (FAILED(r) && r != HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) && r != E_UNEXPECTED) { err = L"Windows couldn't empty the Recycle Bin."; return W_FAIL; }
        return W_OK;
    }
    ULONGLONG cutoff = Cutoff(k->minAgeHours);
    int skipped = 0;
    for (auto& path : KindPaths(*k)) {
        DWORD attr = GetFileAttributesW(path.c_str());
        if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY) || (attr & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        bool emptied = CleanDir(path, *k, cutoff, 0, skipped);
        if (k->removeRoot && emptied) DeleteOne(path, attr);
    }
    if (skipped) Log(L"Clean %ls: %d items in use or protected were left", k->id, skipped);
    return W_OK;
}

static const Handler kCleanHandlers[] = {{L"clean:", CleanRead, CleanWrite, nullptr, F_NOHIST | F_NOSNAP | F_NOWATCH}};
void RegisterCleanupHandlers() { RegisterHandlers(kCleanHandlers, 1); }

// ============================================================ which kinds are picked (Breaker settings: app.clean:<kind>)
bool CleanPicked(const std::wstring& kind) {
    auto has = [&](const std::vector<std::wstring>& v) { return std::find(v.begin(), v.end(), kind) != v.end(); };
    if (has(g_config.cleanOn)) return true;
    if (has(g_config.cleanOff)) return false;
    const Kind* k = FindKind(kind);
    return k && k->onByDefault;
}

void CleanPick(const std::wstring& kind, bool on) {
    auto drop = [&](std::vector<std::wstring>& v) { v.erase(std::remove(v.begin(), v.end(), kind), v.end()); };
    drop(g_config.cleanOn);
    drop(g_config.cleanOff);
    (on ? g_config.cleanOn : g_config.cleanOff).push_back(kind);
}

// ============================================================ the page
static Row Info(const wchar_t* group, const std::wstring& title, const std::wstring& desc, const std::wstring& valueText = L"") {
    Row r;
    r.group = group;
    r.title = title;
    r.desc = desc;
    r.valueText = valueText;
    return r;
}

// Window thread: confirm, clean in the background, then say how much space came back.
static void RunClean(std::vector<std::wstring> kinds, uint64_t expected, bool anyAdmin) {
    if (kinds.empty()) { UiToast(L"Pick at least one kind of file to clean"); return; }
    std::wstring names;
    for (auto& id : kinds) if (const Kind* k = FindKind(id)) names += std::wstring(L"\n  \x2022 ") + k->name;
    std::wstring text = L"Delete these for good?" + names + L"\n\n" +
                        (expected ? L"That's about " + Bytes(expected) + L". " : L"") +
                        L"This can't be undone. Files that are in use are skipped." +
                        (anyAdmin ? L"\n\nWindows will ask for administrator permission for its own folders." : L"");
    if (!UiConfirm(text, L"Clean up")) return;
    auto rep = std::make_shared<ApplyReport>();
    auto freed = std::make_shared<int64_t>(0);
    UiBusy(L"Cleaning up\x2026 You can keep using Breaker.", [kinds, rep, freed] {
        uint64_t before = FreeSpaceAll();
        std::vector<Change> changes;
        for (auto& id : kinds) {
            const Kind* k = FindKind(id);
            changes.push_back({L"clean:" + id, L"1", std::wstring(L"Clean up: ") + (k ? k->name : id.c_str())});
        }
        *rep = ApplyChanges(changes, L"cleanup");
        *freed = (int64_t)FreeSpaceAll() - (int64_t)before;
        InvalidateScan();
    }, [rep, freed] {
        std::wstring msg = *freed > 1024 * 1024 ? L"Cleaned up: " + Bytes((uint64_t)*freed) + L" freed" : L"Cleaned up";
        if (rep->cancelled) msg = rep->ok ? msg + L". Windows' own folders were skipped (no administrator permission)" : L"Nothing was cleaned: administrator permission wasn't given";
        else if (rep->failed) msg += L". Some couldn't be cleaned: " + rep->error;
        UiToast(msg);
        if (UiRoute() == L"system/cleanup") UiReloadPage();
    });
}

void BuildCleanup(std::vector<Row>& rows) {
    Scan scan;
    {
        std::lock_guard<std::mutex> lock(g_scanLock);
        if (g_scan.valid && GetTickCount() - g_scan.at < 120000) scan = g_scan;
    }
    if (!scan.valid) {
        ScanAll(scan);
        std::lock_guard<std::mutex> lock(g_scanLock);
        g_scan = scan;
    }
    // Which kinds are picked is Breaker's own setting, kept on the window thread
    std::map<std::wstring, bool> picked;
    UiSync([&] { for (auto& k : kKinds) picked[k.id] = CleanPicked(k.id); });

    uint64_t selected = 0, biggest = 1;
    std::vector<std::wstring> pickedKinds;
    bool pickedAdmin = false;
    for (auto& k : kKinds) {
        const Measure& m = scan.kinds[k.id];
        biggest = std::max(biggest, m.bytes);
        if (!picked[k.id] || !m.found) continue;
        selected += m.bytes;
        pickedKinds.push_back(k.id);
        if (k.where == Admin) pickedAdmin = true;
    }

    Row sum = Info(L"Clean up", L"Ready to clean: " + Bytes(selected),
                   L"Switch on what you want gone, then press Clean. Nothing is deleted before that, and files that are in use are skipped.");
    sum.actions.push_back({L"Clean", [pickedKinds, selected, pickedAdmin] { RunClean(pickedKinds, selected, pickedAdmin); }});
    sum.actions.push_back({L"Measure again", [] { InvalidateScan(); UiReloadPage(); }});
    rows.push_back(std::move(sum));

    for (auto& k : kKinds) {
        const Measure& m = scan.kinds[k.id];
        Row r;
        r.id = std::wstring(L"app.clean:") + k.id;
        r.group = L"What you can clean";
        r.title = k.name;
        r.label = std::wstring(L"Clean up: ") + k.name;
        std::wstring size;
        if (!m.found) size = L"Nothing here";
        else if (m.bytes == 0 && m.denied) size = L"Only visible with administrator rights";
        else size = (m.denied ? L"At least " : L"") + Bytes(m.bytes) + (m.files ? L"  \x00B7  " + std::to_wstring(m.files) + (m.files == 1 ? L" file" : L" files") : L"");
        r.desc = size + L"\n" + k.desc;
        r.detail = k.where == Admin ? L"In Windows' own folders, so cleaning asks for administrator rights once. Deleting can't be undone, so it isn't in the undo history."
                                    : L"Deleting can't be undone, so it isn't in the undo history.";
        if (k.paths) {
            std::wstring where;
            for (auto& p : KindPaths(k)) where += L"\n" + p;
            if (!where.empty()) r.detail += L"\n\nFolders:" + where + (k.pattern ? std::wstring(L"\nOnly files named ") + k.pattern : L"");
        }
        r.ctl = CtlToggle;
        r.value = picked[k.id] ? L"1" : L"0";
        r.flags = F_NOHIST | F_NOSNAP | F_NOWATCH;
        if (m.found && m.bytes) r.bar = (float)((double)m.bytes / (double)biggest);
        if (m.found && (m.bytes || m.denied)) {
            std::wstring id = k.id;
            uint64_t bytes = m.bytes;
            bool admin = k.where == Admin;
            r.actions.push_back({L"Clean", [id, bytes, admin] { RunClean({id}, bytes, admin); }});
        }
        rows.push_back(std::move(r));
    }
}
