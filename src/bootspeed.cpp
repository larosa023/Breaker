// Breaker - how long the PC takes to start, and what slows it down (Apps > Startup speed)
//
// Windows times every start itself and writes the result to the Diagnostics-Performance event log:
//   100  one start: total time, time until the desktop, and time spent after that starting apps
//   101  an app that made the start slower      102  a driver      103  a service
// That log can usually only be read by administrators. Breaker tries without; when Windows says no, it
// offers to read it once through the elevated helper ("boot.read") and keeps what it found in
// bootspeed.txt, so later visits need no prompt. The switches next to slow apps are the same
// "startup:" settings as the Startup page, so turning one off goes through ApplyChanges and can be undone.
#include "pages.h"
#include <algorithm>
#include <map>

namespace {
struct Boot { std::wstring when; double total = 0, main = 0, post = 0; };   // seconds
struct Slow { int kind = 101; std::wstring when, name, friendly; double total = 0, extra = 0; };
struct Timings {
    std::vector<Boot> boots;      // newest first
    std::vector<Slow> slow;
    bool denied = false, none = false;
    std::wstring error;
    double readAt = 0;            // when the saved copy was read (0 = read just now)
};
}  // namespace

static const wchar_t* kScript =
    L"try{"
    L"$ev=Get-WinEvent -FilterHashtable @{LogName='Microsoft-Windows-Diagnostics-Performance/Operational';Id=100,101,102,103} -MaxEvents 800 -ErrorAction Stop;"
    L"foreach($e in $ev){$h=@{};foreach($d in ([xml]$e.ToXml()).Event.EventData.Data){$h[$d.Name]=$d.'#text'};"
    L"$t=$e.TimeCreated.ToString('yyyy-MM-dd HH:mm');"
    L"if($e.Id -eq 100){(@('B',$t,$h.BootTime,$h.MainPathBootTime,$h.BootPostBootTime) -join [char]9)}"
    L"else{(@('S',$e.Id,$t,$h.Name,$h.FriendlyName,$h.TotalTime,$h.DegradationTime) -join [char]9)}}"
    L"}catch{"
    L"if($_.FullyQualifiedErrorId -like 'NoMatchingEventsFound*'){'NONE'}"
    L"elseif($_.Exception -is [System.UnauthorizedAccessException] -or $_.FullyQualifiedErrorId -like '*Unauthorized*'){'DENIED'}"
    L"else{'ERR'+[char]9+$_.Exception.Message}}";

static std::wstring CachePath() { return DataDir() + L"\\bootspeed.txt"; }

static Timings Parse(const std::wstring& text) {
    Timings t;
    for (auto& raw : Split(text, L"\n")) {
        std::wstring line = raw;
        while (!line.empty() && (line.back() == L'\r' || line.back() == L' ')) line.pop_back();
        auto f = Split(line, L"\t", true);
        if (f.empty()) continue;
        if (f[0] == L"DENIED") t.denied = true;
        else if (f[0] == L"NONE") t.none = true;
        else if (f[0] == L"ERR") t.error = f.size() > 1 ? f[1] : L"";
        else if (f[0] == L"B" && f.size() >= 5) {
            Boot b;
            b.when = f[1];
            b.total = _wtof(f[2].c_str()) / 1000;
            b.main = _wtof(f[3].c_str()) / 1000;
            b.post = _wtof(f[4].c_str()) / 1000;
            if (b.total > 0) t.boots.push_back(b);
        } else if (f[0] == L"S" && f.size() >= 7) {
            Slow s;
            s.kind = _wtoi(f[1].c_str());
            s.when = f[2];
            s.name = f[3];
            s.friendly = f[4];
            s.total = _wtof(f[5].c_str()) / 1000;
            s.extra = _wtof(f[6].c_str()) / 1000;
            if (!s.name.empty()) t.slow.push_back(s);
        }
    }
    return t;
}

// Blocking. Reads the log as the current user; "DENIED" when only administrators may.
static std::wstring ReadLog() {
    std::wstring out;
    if (!RunPowerShell(kScript, &out, 90000)) return L"ERR\tWindows didn't answer in time.";
    return out;
}

// ============================================================ elevated read: boot.read = <file to write>
static bool BootRead(const std::wstring&, std::wstring& out) {
    out = L"";
    return true;
}

static WriteResult BootWrite(const std::wstring&, const std::wstring& path, std::wstring& err) {
    // Only ever writes Breaker's own file
    if (path.size() < 14 || _wcsicmp(path.c_str() + path.size() - 14, L"\\bootspeed.txt") != 0) { err = L"Unexpected file."; return W_FAIL; }
    std::wstring out = ReadLog();
    if (out.find(L"DENIED") != std::wstring::npos && !IsElevated()) return W_DENIED;
    if (!WriteUtf8FileAtomic(path, L"#" + std::to_wstring((long long)NowUnix()) + L"\n" + out)) { err = L"Couldn't save the timings."; return W_FAIL; }
    return W_OK;
}

static const Handler kBootHandlers[] = {{L"boot.read", BootRead, BootWrite, nullptr, F_NOHIST | F_NOSNAP | F_NOWATCH}};
void RegisterBootHandlers() { RegisterHandlers(kBootHandlers, 1); }

// ============================================================ the page
static Row Info(const wchar_t* group, const std::wstring& title, const std::wstring& desc, const std::wstring& valueText = L"") {
    Row r;
    r.group = group;
    r.title = title;
    r.desc = desc;
    r.valueText = valueText;
    return r;
}

static std::wstring Secs(double s) {
    wchar_t buf[32];
    swprintf(buf, 32, s >= 100 ? L"%.0f s" : L"%.1f s", s);
    return buf;
}

static std::wstring ShortDate(const std::wstring& when) {   // "2026-12-03 08:12" -> "Dec 3"
    static const wchar_t* months[] = {L"Jan", L"Feb", L"Mar", L"Apr", L"May", L"Jun", L"Jul", L"Aug", L"Sep", L"Oct", L"Nov", L"Dec"};
    if (when.size() < 10) return when;
    int m = _wtoi(when.substr(5, 2).c_str()), d = _wtoi(when.substr(8, 2).c_str());
    if (m < 1 || m > 12) return when;
    return std::wstring(months[m - 1]) + L" " + std::to_wstring(d);
}

static std::wstring LongDate(const std::wstring& when) { return ShortDate(when) + (when.size() >= 16 ? L", " + when.substr(11, 5) : L""); }

static void ReadTimings() {
    std::wstring path = CachePath();
    UiBusy(L"Reading startup timings\x2026", [path] {
        ApplyReport rep = ApplyChanges({{L"boot.read", path, L"Read startup timings"}}, L"user");
        if (rep.cancelled) Ui([] { UiToast(L"Startup timings need administrator permission to read"); });
        else if (rep.failed) { std::wstring e = rep.error; Ui([e] { UiToast(L"Couldn't read the startup timings: " + e); }); }
    }, [] { if (UiRoute() == L"apps/bootspeed") UiReloadPage(); });
}

static bool MatchesStartup(const Row& r, const Slow& s) {
    std::wstring exe = ToLower(s.name), stem = exe;
    if (stem.size() > 4 && stem.compare(stem.size() - 4, 4, L".exe") == 0) stem.resize(stem.size() - 4);
    std::wstring cmd = ToLower(r.desc.substr(0, r.desc.find(L'\n')));
    std::wstring title = ToLower(r.title);
    if (cmd.find(L"\\" + exe) != std::wstring::npos || cmd.find(L"\"" + exe) != std::wstring::npos || StartsWith(cmd, exe.c_str())) return true;
    return title == stem || (!s.friendly.empty() && title == ToLower(s.friendly));
}

void BuildBootSpeed(std::vector<Row>& rows) {
    Timings t = Parse(ReadLog());
    bool fromCache = false;
    if (t.denied) {
        std::wstring saved;
        if (ReadUtf8File(CachePath(), saved) && !saved.empty() && saved[0] == L'#') {
            Timings c = Parse(saved.substr(saved.find(L'\n') + 1));
            c.readAt = _wtof(saved.substr(1, saved.find(L'\n')).c_str());
            if (!c.denied) { t = c; fromCache = true; }
        }
    } else if (t.error.empty()) {
        WriteUtf8FileAtomic(CachePath(), L"#" + std::to_wstring((long long)NowUnix()) + L"\n" + [&] {
            std::wstring s;   // keep a copy, so the page still has something if the log becomes unreadable later
            for (auto& b : t.boots) s += L"B\t" + b.when + L"\t" + std::to_wstring((long long)(b.total * 1000)) + L"\t" + std::to_wstring((long long)(b.main * 1000)) + L"\t" + std::to_wstring((long long)(b.post * 1000)) + L"\n";
            for (auto& x : t.slow) s += L"S\t" + std::to_wstring(x.kind) + L"\t" + x.when + L"\t" + x.name + L"\t" + x.friendly + L"\t" + std::to_wstring((long long)(x.total * 1000)) + L"\t" + std::to_wstring((long long)(x.extra * 1000)) + L"\n";
            if (t.none) s += L"NONE\n";
            return s;
        }());
    }

    // Firmware time is in the registry, readable by everyone
    DWORD fw = 0;
    bool haveFw = RegReadDword(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Power", L"FwPOSTTime", fw) && fw > 0 && fw < 600000;

    if (t.denied) {
        Row r = Info(L"Startup time", L"Windows keeps startup timings in a log only administrators can read",
                     L"Breaker reads it once with your permission and remembers what it found, so you won't be asked every time.");
        r.actions.push_back({L"Read timings", [] { ReadTimings(); }});
        rows.push_back(std::move(r));
    } else if (!t.error.empty()) {
        rows.push_back(Info(L"Startup time", L"Couldn't read Windows' startup timings", t.error));
    } else if (t.boots.empty()) {
        rows.push_back(Info(L"Startup time", L"Windows hasn't timed a start yet",
                            L"It times each start a little while after you sign in. Restart and check back, or make sure the Diagnostic Policy Service is running."));
    }

    if (!t.boots.empty()) {
        const Boot& last = t.boots[0];
        Row r = Info(L"Startup time", L"Last start", L"On " + LongDate(last.when) + L". The desktop was ready after " + Secs(last.main) +
                         L", then Windows spent " + Secs(last.post) + L" starting apps and services in the background.", Secs(last.total));
        if (fromCache) {
            r.desc += L"\nRead " + FormatWhen(t.readAt) + L". Newer starts show after you read the log again.";
            r.actions.push_back({L"Read again", [] { ReadTimings(); }});
        }
        rows.push_back(std::move(r));

        size_t n = std::min<size_t>(t.boots.size(), 14);
        Row chart;
        chart.group = L"Startup time";
        chart.title = n == 1 ? L"The last start" : L"The last " + std::to_wstring(n) + L" starts";
        chart.chartUnit = L"s";
        double sum = 0;
        for (size_t i = n; i-- > 0;) {
            const Boot& b = t.boots[i];
            chart.chart.push_back((float)b.total);
            chart.chartLabels.push_back(n <= 8 || i % 2 == 0 ? ShortDate(b.when) : L"");
            chart.chartTips.push_back(LongDate(b.when) + L": " + Secs(b.total) + L" (desktop after " + Secs(b.main) + L")");
            sum += b.total;
        }
        chart.chartHi = (int)chart.chart.size() - 1;
        chart.valueText = L"Average " + Secs(sum / n);
        rows.push_back(std::move(chart));
    }
    if (haveFw)
        rows.push_back(Info(L"Startup time", L"Before Windows (BIOS or UEFI)",
                            L"Time your PC's firmware takes before Windows starts loading. Fast Boot in the BIOS settings can shorten it.", Secs(fw / 1000.0)));

    // What slowed the last few starts down: only events since the 10th most recent start
    if (!t.boots.empty()) {
        size_t window = std::min<size_t>(t.boots.size(), 10);
        std::wstring since = t.boots[window - 1].when.substr(0, 10);
        struct Agg { Slow s; int count = 0; double extra = 0; };
        std::map<std::wstring, Agg> apps, others;
        for (auto& s : t.slow) {
            if (s.when.substr(0, 10) < since) continue;
            auto& m = s.kind == 101 ? apps : others;
            Agg& a = m[ToLower(s.name) + L"|" + std::to_wstring(s.kind)];
            a.s = s;
            ++a.count;
            a.extra += s.extra;
        }
        auto sorted = [](std::map<std::wstring, Agg>& m) {
            std::vector<Agg> v;
            for (auto& kv : m) v.push_back(kv.second);
            std::sort(v.begin(), v.end(), [](const Agg& a, const Agg& b) { return a.extra > b.extra; });
            return v;
        };
        std::wstring ofLast = L" of your last " + std::to_wstring(window) + (window == 1 ? L" start" : L" starts");
        auto howMuch = [&](const Agg& a) {
            return L"Added about " + Secs(a.extra / a.count) + L" to " + (a.count == 1 ? std::wstring(L"1") : std::to_wstring(a.count)) + ofLast;
        };

        std::vector<Row> startup;
        BuildStartupList(startup);
        auto appList = sorted(apps);
        if (appList.empty()) {
            rows.push_back(Info(L"Apps that slowed it down", L"No app slowed your recent starts", L"Windows didn't flag any app" + ofLast + L"."));
        }
        for (size_t i = 0; i < appList.size() && i < 12; ++i) {
            const Agg& a = appList[i];
            std::wstring name = a.s.friendly.empty() ? a.s.name : a.s.friendly;
            auto it = std::find_if(startup.begin(), startup.end(), [&](const Row& r) { return MatchesStartup(r, a.s); });
            if (it != startup.end()) {
                Row r = *it;
                r.group = L"Apps that slowed it down";
                r.title = name;
                r.desc = howMuch(a) + L". Turn it off to stop it starting with Windows.\n" + it->desc.substr(0, it->desc.find(L'\n'));
                rows.push_back(std::move(r));
            } else {
                Row r = Info(L"Apps that slowed it down", name, howMuch(a) + L". It isn't in your startup list, so Windows, a service, a scheduled task or another app starts it (" + a.s.name + L").");
                r.actions.push_back({L"Startup apps in Windows", [] { OpenTarget(L"ms-settings:startupapps"); }});
                rows.push_back(std::move(r));
            }
        }
        auto otherList = sorted(others);
        for (size_t i = 0; i < otherList.size() && i < 8; ++i) {
            const Agg& a = otherList[i];
            bool service = a.s.kind == 103;
            Row r = Info(L"Drivers and services that slowed it down", a.s.friendly.empty() ? a.s.name : a.s.friendly,
                         howMuch(a) + L". " + (service ? L"A service (" : L"A driver (") + a.s.name + L").");
            if (service) r.actions.push_back({L"Services", [] { UiNavigate(L"advanced/services"); }});
            rows.push_back(std::move(r));
        }
        size_t on = 0;
        for (auto& r : startup) if (r.value != L"0") ++on;
        Row all = Info(L"Everything that starts with Windows", on == 1 ? L"1 app starts when you sign in" : std::to_wstring(on) + L" apps start when you sign in",
                       L"Fewer apps at sign-in means a faster start. The Startup page lists them all with a switch each.");
        all.actions.push_back({L"Open Startup", [] { UiNavigate(L"apps/startup"); }});
        rows.push_back(std::move(all));
    }
}
