// Breaker - app updates through winget (Apps > Updates)
//
// "winget upgrade" lists programs with a newer version. Its output is a text table, so it's read by the
// column positions of its header (the words in the header are translated, the layout isn't). Updates run
// one at a time on their own thread, never on the window thread; the page shows where each one is.
#include "pages.h"
#include <algorithm>
#include <deque>
#include <map>
#include <mutex>
#include <thread>

namespace {
struct Pkg {
    std::wstring name, id, version, available, source;
    bool idCut = false;           // winget shortened the id to fit its table ("Microsoft.VCRedist.2015+.x6…")
};

enum State { Idle, Waiting, Updating, Done, Failed };
struct Status {
    State state = Idle;
    std::wstring note;            // why it failed, or a note after success
};

std::mutex g_lock;
std::vector<Pkg> g_list;
bool g_listed = false;
DWORD g_listedAt = 0;
std::wstring g_listError;
std::map<std::wstring, Status> g_status;
std::deque<std::wstring> g_queue;
bool g_running = false, g_stopAfter = false;
int g_batchDone = 0, g_batchFailed = 0, g_batchTotal = 0;
}  // namespace

static std::wstring WingetExe() {
    std::wstring alias = ExpandEnv(L"%LOCALAPPDATA%\\Microsoft\\WindowsApps\\winget.exe");
    return FileExists(alias) ? alias : L"winget.exe";
}

static std::wstring Quote(const std::wstring& s) { return L"\"" + s + L"\""; }

// ============================================================ reading winget's table
static std::wstring Clean(const std::wstring& line) {
    std::wstring s = line;
    size_t cr = s.find_last_of(L'\r');                 // progress spinners redraw the line with \r
    if (cr != std::wstring::npos) s = s.substr(cr + 1);
    std::wstring out;                                   // drop any terminal color codes
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == 0x1b && i + 1 < s.size() && s[i + 1] == L'[') {
            i += 2;
            while (i < s.size() && !(s[i] >= 0x40 && s[i] <= 0x7e)) ++i;
            continue;
        }
        out += s[i];
    }
    return out;
}

static std::wstring Field(const std::wstring& line, size_t from, size_t to) {
    if (from >= line.size()) return L"";
    return Trim(line.substr(from, to == std::wstring::npos ? std::wstring::npos : to - from));
}

static bool ParseUpgradeTable(const std::wstring& text, std::vector<Pkg>& out) {
    std::vector<std::wstring> lines;
    for (auto& l : Split(text, L"\n", true)) lines.push_back(Clean(l));
    size_t dash = std::wstring::npos;
    for (size_t i = 1; i < lines.size(); ++i) {
        std::wstring t = Trim(lines[i]);
        if (t.size() >= 10 && t.find_first_not_of(L'-') == std::wstring::npos) { dash = i; break; }
    }
    if (dash == std::wstring::npos) return false;
    const std::wstring& head = lines[dash - 1];
    std::vector<size_t> cols;
    for (size_t i = 0; i < head.size(); ++i)
        if (head[i] != L' ' && (i == 0 || head[i - 1] == L' ')) cols.push_back(i);
    if (cols.size() < 4) return false;
    for (size_t i = dash + 1; i < lines.size(); ++i) {
        const std::wstring& l = lines[i];
        if (Trim(l).empty()) break;                     // the end of the first table (a second one lists pinned apps)
        if (l.size() <= cols[3]) continue;
        Pkg p;
        p.name = Field(l, 0, cols[1]);
        p.id = Field(l, cols[1], cols[2]);
        p.version = Field(l, cols[2], cols[3]);
        p.available = Field(l, cols[3], cols.size() > 4 ? cols[4] : std::wstring::npos);
        if (cols.size() > 4) p.source = Field(l, cols[4], std::wstring::npos);
        if (p.id.empty() || p.available.empty() || p.id.find(L' ') != std::wstring::npos) continue;
        if (p.id.back() == L'\x2026') { p.idCut = true; p.id.pop_back(); }
        out.push_back(std::move(p));
    }
    return true;
}

// Blocking: asks winget what can be updated.
static void ListUpdates() {
    std::wstring out;
    DWORD code = 1;
    std::wstring exe = WingetExe();
    bool ran = RunCapture(Quote(exe) + L" upgrade --accept-source-agreements --disable-interactivity", &out, 180000, &code);
    std::vector<Pkg> list;
    bool parsed = ran && ParseUpgradeTable(out, list);
    if (ran && !parsed && code != 0) {                  // older winget doesn't know --disable-interactivity
        out.clear();
        ran = RunCapture(Quote(exe) + L" upgrade --accept-source-agreements", &out, 180000, &code);
        parsed = ran && ParseUpgradeTable(out, list);
    }
    std::wstring err;
    if (!ran && out.empty()) err = L"winget didn't answer.";
    else if (!parsed && out.empty() && code != 0) err = L"winget isn't installed.";
    else if (!parsed && code != 0) {
        // Show winget's own last line, which says what went wrong
        auto ls = Split(out, L"\n");
        for (auto it = ls.rbegin(); it != ls.rend(); ++it) { std::wstring t = Trim(Clean(*it)); if (t.size() > 3) { err = t; break; } }
        if (err.empty()) err = L"winget stopped with an error.";
    }
    std::lock_guard<std::mutex> lock(g_lock);
    g_list = std::move(list);
    g_listError = err;
    g_listed = true;
    g_listedAt = GetTickCount();
    for (auto it = g_status.begin(); it != g_status.end();)   // forget finished ones that are no longer listed
        it = (it->second.state == Done || it->second.state == Failed) ? g_status.erase(it) : std::next(it);
}

// ============================================================ updating
static std::wstring FailureText(DWORD code, const std::wstring& output) {
    switch (code) {
        case 0x8A15002B: return L"winget found no newer version for this PC.";
        case 0x8A150101: return L"The app is running. Close it and try again.";
        case 0x8A150102: return L"Another installation is running. Try again when it's finished.";
        case 0x8A150103: return L"A file the installer needs is in use. Close the app and try again.";
        case 0x8A150105: return L"There isn't enough disk space.";
        case 0x8A150107: return L"No internet connection.";
        case 0x8A15010C: return L"The installer was cancelled (or administrator permission wasn't given).";
        case 0x8A150014: return L"winget couldn't find this app any more. Try Check again.";
        default: break;
    }
    auto ls = Split(output, L"\n");
    for (auto it = ls.rbegin(); it != ls.rend(); ++it) {
        std::wstring t = Trim(Clean(*it));
        if (t.size() > 3 && t.find_first_not_of(L"-\\|/ \x2588\x2592") != std::wstring::npos) return t;
    }
    wchar_t buf[64];
    swprintf(buf, 64, L"The installer stopped with code 0x%08lX.", code);
    return buf;
}

static void RefreshPage() {
    Ui([] { if (UiRoute() == L"apps/updates") UiReloadPage(); });
}

static void Worker() {
    for (;;) {
        std::wstring id;
        bool cut = false;
        {
            std::lock_guard<std::mutex> lock(g_lock);
            if (g_queue.empty() || g_stopAfter) {
                for (auto& q : g_queue) g_status[q] = {};
                g_queue.clear();
                g_running = false;
                g_stopAfter = false;
                break;
            }
            id = g_queue.front();
            g_queue.pop_front();
            g_status[id] = {Updating, L""};
            for (auto& p : g_list) if (p.id == id) cut = p.idCut;
        }
        RefreshPage();
        // A shortened id is matched as a prefix; winget refuses if that fits more than one app.
        std::wstring cmd = Quote(WingetExe()) + L" upgrade --id " + Quote(id) + (cut ? L"" : L" --exact") +
                           L" --silent --accept-source-agreements --accept-package-agreements --disable-interactivity";
        std::wstring out;
        DWORD code = 1;
        bool finished = RunCapture(cmd, &out, 45 * 60 * 1000, &code);
        Status st;
        if (finished && (code == 0 || code == 0x8A150109)) {
            st.state = Done;
            if (code == 0x8A150109) st.note = L"Restart the PC to finish.";
        } else {
            st.state = Failed;
            st.note = finished ? FailureText(code, out) : L"The installer took too long and was stopped.";
            Log(L"winget upgrade %ls failed: 0x%08lx", id.c_str(), code);
        }
        {
            std::lock_guard<std::mutex> lock(g_lock);
            g_status[id] = st;
            if (st.state == Done) ++g_batchDone; else ++g_batchFailed;
        }
        RefreshPage();
    }
    int done, failed;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        done = g_batchDone;
        failed = g_batchFailed;
    }
    Ui([done, failed] {
        std::wstring msg = done == 1 ? L"Updated 1 app" : L"Updated " + std::to_wstring(done) + L" apps";
        if (failed) msg += L". " + std::to_wstring(failed) + (failed == 1 ? L" couldn't be updated; its row says why" : L" couldn't be updated; their rows say why");
        if (!done && failed) msg = failed == 1 ? L"The update didn't go through; its row says why" : L"The updates didn't go through; their rows say why";
        UiToast(msg);
        if (UiRoute() == L"apps/updates") UiReloadPage();
    });
}

// Window thread
static void Enqueue(const std::vector<std::wstring>& ids) {
    bool start = false;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        for (auto& id : ids) {
            State s = g_status[id].state;
            if (s == Waiting || s == Updating || s == Done) continue;
            g_status[id] = {Waiting, L""};
            g_queue.push_back(id);
        }
        if (!g_running && !g_queue.empty()) {
            g_running = true;
            g_stopAfter = false;
            g_batchDone = g_batchFailed = 0;
            start = true;
        }
        g_batchTotal = g_batchDone + g_batchFailed + (int)g_queue.size() + (g_running && !start ? 1 : 0);
    }
    if (start) std::thread(Worker).detach();
    UiReloadPage();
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

static const wchar_t* kAgreeNote = L"Installers run silently, and some ask for administrator permission. Like winget itself, updating accepts each app's license terms.";

void BuildAppUpdates(std::vector<Row>& rows) {
    bool needList;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        needList = !g_running && (!g_listed || GetTickCount() - g_listedAt > 10 * 60 * 1000);
    }
    if (needList) ListUpdates();

    std::vector<Pkg> list;
    std::map<std::wstring, Status> status;
    std::wstring error;
    bool running, stopping;
    int done, failed, total;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        list = g_list;
        status = g_status;
        error = g_listError;
        running = g_running;
        stopping = g_stopAfter;
        done = g_batchDone;
        failed = g_batchFailed;
        total = g_batchTotal;
    }

    if (!error.empty()) {
        Row r = Info(L"App updates", L"Couldn't ask winget for updates", error == L"winget isn't installed."
                         ? L"winget comes with App Installer from the Microsoft Store. Install or update it, then check again."
                         : error);
        r.alert = true;
        if (error == L"winget isn't installed.") r.actions.push_back({L"Get App Installer", [] { OpenTarget(L"ms-windows-store://pdp/?productid=9NBLGGH4NNS1"); }});
        r.actions.push_back({L"Check again", [] { { std::lock_guard<std::mutex> lock(g_lock); g_listed = false; } UiReloadPage(); }});
        rows.push_back(std::move(r));
        return;
    }

    std::vector<std::wstring> pending;
    for (auto& p : list) {
        State s = status.count(p.id) ? status[p.id].state : Idle;
        if (s == Idle || s == Failed) pending.push_back(p.id);
    }

    Row sum;
    sum.group = L"App updates";
    if (running) {
        int n = std::min(total, done + failed + 1);
        sum.title = stopping ? L"Stopping after this update" : L"Updating " + std::to_wstring(n) + L" of " + std::to_wstring(total);
        sum.desc = L"You can keep using Breaker, or close it: the update that's running finishes either way.";
        if (!stopping) sum.actions.push_back({L"Stop after this one", [] { { std::lock_guard<std::mutex> lock(g_lock); g_stopAfter = true; } UiReloadPage(); }});
    } else if (list.empty()) {
        sum.title = L"Your apps are up to date";
        sum.desc = L"winget found nothing newer for the programs it knows. Store apps update in the Microsoft Store.";
        sum.valueText = L"\x2713";
    } else {
        sum.title = pending.empty() ? L"All done" : pending.size() == 1 ? L"1 update available" : std::to_wstring(pending.size()) + L" updates available";
        sum.desc = kAgreeNote;
        if (!pending.empty())
            sum.actions.push_back({L"Update all", [pending] {
                std::wstring text = L"Update " + (pending.size() == 1 ? std::wstring(L"1 app") : std::to_wstring(pending.size()) + L" apps") +
                                    L" with winget?\n\nThey update one at a time. " + kAgreeNote;
                if (UiConfirm(text, L"Update all")) Enqueue(pending);
            }});
    }
    if (!running)
        sum.actions.push_back({L"Check again", [] {
            { std::lock_guard<std::mutex> lock(g_lock); g_listed = false; }
            UiReloadPage();
        }});
    rows.push_back(std::move(sum));

    // Waiting and failed ones first, finished ones in their own group at the end
    std::stable_sort(list.begin(), list.end(), [&](const Pkg& a, const Pkg& b) {
        bool da = status.count(a.id) && status[a.id].state == Done, db = status.count(b.id) && status[b.id].state == Done;
        return da < db;
    });
    for (auto& p : list) {
        Status st = status.count(p.id) ? status[p.id] : Status{};
        Row r = Info(st.state == Done ? L"Updated" : L"Updates", p.name,
                     (p.idCut ? p.id + L"\x2026" : p.id) + L"  \x00B7  " + p.version + L"  \x2192  " + p.available +
                         (p.source.empty() ? L"" : L"  \x00B7  " + p.source));
        switch (st.state) {
            case Waiting: r.valueText = L"Waiting"; break;
            case Updating: r.valueText = L"Updating\x2026"; break;
            case Done: r.valueText = L"Updated \x2713"; break;
            case Failed: r.valueText = L"Didn't update"; r.alert = true; break;
            default: break;
        }
        if (!st.note.empty()) r.desc += L"\n" + st.note;
        if (st.state == Idle || st.state == Failed) {
            std::wstring id = p.id, name = p.name;
            r.actions.push_back({st.state == Failed ? L"Try again" : L"Update", [id, name] {
                if (UiConfirm(L"Update " + name + L" with winget?\n\n" + kAgreeNote, L"Update")) Enqueue({id});
            }});
        }
        rows.push_back(std::move(r));
    }
}
