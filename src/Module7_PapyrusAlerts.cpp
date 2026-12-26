#include "PCH.h"
#include "Module7_PapyrusAlerts.h"

#include "DiagnosticCore.h"
#include "MiinIni.h"
#include "miin/format.hpp"

#include <cmath>
#include <fstream>

namespace miin {

namespace {
    using Severity = RE::BSScript::ErrorLogger::Severity;

    const char* severityName(int s) noexcept {
        switch (static_cast<Severity>(s)) {
            case Severity::kInfo:    return "info";
            case Severity::kWarning: return "warning";
            case Severity::kError:   return "error";
            case Severity::kFatal:   return "fatal";
            default:                 return "unknown";
        }
    }

    // The VM's strings are in the system ANSI code page; JSON must be UTF-8.
    std::string acpToUtf8(const std::string& s) {
        if (s.empty()) {
            return s;
        }
        const int wn = ::MultiByteToWideChar(CP_ACP, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
        if (wn <= 0) {
            return {};
        }
        std::wstring w(static_cast<std::size_t>(wn), L'\0');
        ::MultiByteToWideChar(CP_ACP, 0, s.data(), static_cast<int>(s.size()), w.data(), wn);
        const int un = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), wn, nullptr, 0, nullptr, nullptr);
        if (un <= 0) {
            return {};
        }
        std::string u(static_cast<std::size_t>(un), '\0');
        ::WideCharToMultiByte(CP_UTF8, 0, w.data(), wn, u.data(), un, nullptr, nullptr);
        return u;
    }

    // Input must already be UTF-8; only control characters and JSON metacharacters are escaped.
    void jsonEscape(std::string& out, const std::string& s) {
        for (unsigned char c : s) {
            switch (c) {
                case '"':  out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (c < 0x20) {
                        static const char* H = "0123456789abcdef";
                        out += "\\u00";
                        out += H[c >> 4];
                        out += H[c & 0xF];
                    } else {
                        out += static_cast<char>(c);
                    }
            }
        }
    }

    std::string jsonNum(float v) {
        return std::isfinite(v) ? std::to_string(v) : std::string("null");
    }

    std::string firstLine(const std::string& s, std::size_t cap) {
        auto e = s.find_first_of("\r\n");
        std::string l = s.substr(0, e == std::string::npos ? s.size() : e);
        if (l.size() > cap) {
            l.resize(cap);
            l += "...";
        }
        return l;
    }
}

Module7_PapyrusAlerts& Module7_PapyrusAlerts::Get() noexcept {
    static Module7_PapyrusAlerts s_mod;
    return s_mod;
}

std::string Module7_PapyrusAlerts::signature(const char* a_msg) {
    std::string out;
    if (!a_msg) {
        return out;
    }
    std::size_t n = 0;
    while (a_msg[n] && a_msg[n] != '\n' && a_msg[n] != '\r' && n < 400) {
        ++n;
    }
    std::size_t i = 0;
    while (i < n) {
        const auto isHex = [&](std::size_t k) { return std::isxdigit(static_cast<unsigned char>(a_msg[k])) != 0; };
        const bool wordStart = i == 0 || !std::isalnum(static_cast<unsigned char>(a_msg[i - 1]));
        if (wordStart && a_msg[i] == '0' && i + 1 < n && (a_msg[i + 1] == 'x' || a_msg[i + 1] == 'X')) {
            std::size_t j = i + 2;
            while (j < n && isHex(j)) ++j;
            out += '#';
            i = j;
            continue;
        }
        if (wordStart && isHex(i)) {
            std::size_t j = i;
            bool digit = false;
            while (j < n && isHex(j)) {
                digit = digit || std::isdigit(static_cast<unsigned char>(a_msg[j]));
                ++j;
            }
            const bool wordEnd = j == n || !std::isalnum(static_cast<unsigned char>(a_msg[j]));
            if (wordEnd && digit && j - i >= 6) {
                out += '#';
                i = j;
                continue;
            }
            out.append(a_msg + i, j - i);
            i = j;
            continue;
        }
        out += a_msg[i++];
    }
    if (out.size() > 200) {
        // Keep the readable prefix but add a hash of the WHOLE normalised line, so two messages that first differ
        // after 200 chars stay distinct. FNV-1a 64.
        std::uint64_t h = 14695981039346656037ULL;
        for (unsigned char c : out) {
            h = (h ^ c) * 1099511628211ULL;
        }
        char hx[18];
        Appender a(hx, sizeof(hx));
        a.ch('|');
        a.hex(h, 16);
        a.finish();
        out.resize(200);
        out += hx;
    }
    return out;
}

void Module7_PapyrusAlerts::onPostLoad() noexcept {
    const auto m = ini::readFlat();
    const bool on = ini::truthy(m, "papyrusalerts");
    m_notify = ini::truthy(m, "papyrusalertsnotify");
    m_warnings = ini::truthy(m, "papyrusalertswarnings");
    m_repeatMs = ini::number(m, "papyrusalertsrepeatsec", 300) * 1000ULL;
    m_bootMs = ini::number(m, "papyrusalertsbootsec", 90) * 1000ULL;
    m_enabled.store(on, std::memory_order_relaxed);
    if (!on) {
        logger::info("Miin M7: PapyrusAlerts disabled (set PapyrusAlerts=1 in Miin.ini to arm)");
    }
}

void Module7_PapyrusAlerts::onDataLoaded() noexcept {
    if (!enabled()) {
        return;
    }
    try {
        install();
    } catch (...) {  // noexcept entry point: any setup failure disarms instead of terminating
        m_enabled.store(false, std::memory_order_relaxed);
        logger::error("Miin M7: setup threw -- PapyrusAlerts NOT armed");
    }
}

void Module7_PapyrusAlerts::install() {
    if (auto dir = SKSE::log::log_directory()) {
        m_path = (*dir / "Miin_papyrus.jsonl").wstring();
        std::ofstream(m_path, std::ios::trunc);  // one file per session, like the Papyrus log
    } else {
        logger::warn("Miin M7: no SKSE log directory -- records will be counted as writeFailed");
    }
    auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
    if (!vm) {
        logger::warn("Miin M7: no VM at kDataLoaded -- PapyrusAlerts NOT armed");
        m_enabled.store(false, std::memory_order_relaxed);
        return;
    }
    vm->RegisterForLogEvent(this);  // the engine's own registration path
    if (auto* holder = RE::ScriptEventSourceHolder::GetSingleton()) {
        holder->AddEventSink<RE::TESLoadGameEvent>(this);
    }
    logger::info("Miin M7: LogEvent sink registered (notify={}, warnings={}, repeat={}s, boot={}s)",
                 m_notify.load(), m_warnings.load(), m_repeatMs.load() / 1000, m_bootMs / 1000);
    if (::GetModuleHandleW(L"OpenPapyrus.dll")) {
        if (auto dir = SKSE::log::log_directory()) {
            auto log = dir->parent_path() / "Logs" / "Script" / "Papyrus.0.log";
            std::thread([this, log]() { tailLoop(log); }).detach();
            logger::info("Miin M7: Open Papyrus loaded (it posts errors without LogEvent) -- tailing {}", log.string());
        } else {
            logger::warn("Miin M7: Open Papyrus loaded but no log directory -- errors will not be seen");
        }
    }
}

void Module7_PapyrusAlerts::tailLoop(std::filesystem::path a_log) {
    std::error_code ec;
    std::uint64_t offset = std::filesystem::file_size(a_log, ec);  // like a sink: only what is posted from now on
    if (ec) {
        offset = 0;
    }
    std::string carry;
    while (enabled() && !m_sinkLive.load(std::memory_order_relaxed)) {
        ::Sleep(500);
        try {
            const auto size = std::filesystem::file_size(a_log, ec);
            if (ec || size == offset) {
                continue;
            }
            if (size < offset) {  // rotated or truncated: a new file
                offset = 0;
                carry.clear();
            }
            std::ifstream f(a_log, std::ios::binary);  // MSVC opens shared (_SH_DENYNO); the game keeps writing
            if (!f) {
                continue;
            }
            f.seekg(static_cast<std::streamoff>(offset));
            std::string chunk(static_cast<std::size_t>(std::min<std::uint64_t>(size - offset, 1ULL << 20)), '\0');
            f.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
            chunk.resize(static_cast<std::size_t>(f.gcount()));
            offset += chunk.size();
            carry += chunk;
            std::size_t start = 0;
            for (std::size_t nl; (nl = carry.find('\n', start)) != std::string::npos; start = nl + 1) {
                std::string_view line(carry.data() + start, nl - start);
                if (!line.empty() && line.back() == '\r') {
                    line.remove_suffix(1);
                }
                tailLine(line);
            }
            carry.erase(0, start);
            if (carry.size() > kMaxMessage) {
                carry.clear();
            }
        } catch (...) {
            m_dropped.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (m_sinkLive.load(std::memory_order_relaxed)) {
        logger::info("Miin M7: a LogEvent arrived -- the Open Papyrus log tailer stopped (the sink covers it now)");
    }
}

// "[12/16/2026 - 08:35:45PM] error: msg" -- Open Papyrus writes the severity lowercase (vanilla capitalised it); stack
// continuation lines (tab-indented) carry no severity and are skipped, as the sink only ever saw the message.
void Module7_PapyrusAlerts::tailLine(std::string_view a_line) {
    const auto close = a_line.find("] ");
    if (a_line.empty() || a_line.front() != '[' || close == std::string_view::npos) {
        return;
    }
    auto rest = a_line.substr(close + 2);
    const auto starts = [&](std::string_view p) {
        return rest.size() >= p.size() && ::_strnicmp(rest.data(), p.data(), p.size()) == 0;
    };
    Severity sev;
    if (starts("error: ")) {
        sev = Severity::kError;
        rest.remove_prefix(7);
    } else if (starts("warning: ")) {
        sev = Severity::kWarning;
        rest.remove_prefix(9);
    } else {
        return;
    }
    m_tailed.fetch_add(1, std::memory_order_relaxed);
    const std::string msg(rest.substr(0, kMaxMessage));
    handle(sev, msg.c_str());
}

// the output switches and the repeat window. PapyrusAlerts itself registers the sink at kDataLoaded and
// PapyrusAlertsBootSec only matters at boot, so both wait for the next launch.
void Module7_PapyrusAlerts::onConfigReload(const miin::ini::FlatMap& a_ini) {
    m_notify.store(ini::truthy(a_ini, "papyrusalertsnotify"), std::memory_order_relaxed);
    m_warnings.store(ini::truthy(a_ini, "papyrusalertswarnings"), std::memory_order_relaxed);
    m_repeatMs.store(ini::number(a_ini, "papyrusalertsrepeatsec", 300) * 1000ULL, std::memory_order_relaxed);
    logger::info("Miin M7: reloaded notify={} warnings={} repeat={}s", m_notify.load(), m_warnings.load(),
                 m_repeatMs.load() / 1000);
}

RE::BSEventNotifyControl Module7_PapyrusAlerts::ProcessEvent(
    const RE::TESLoadGameEvent*, RE::BSTEventSource<RE::TESLoadGameEvent>*) {
    m_loadTick.store(::GetTickCount64(), std::memory_order_relaxed);
    try {  // off this event's dispatch: file I/O runs as a main-thread task, not under the source's lock
        if (auto* tasks = SKSE::GetTaskInterface()) {
            tasks->AddTask([this]() {
                try {
                    writeSummary("load");
                } catch (...) {
                    m_summaryFailed.fetch_add(1, std::memory_order_relaxed);
                }
            });
        } else {
            m_summaryFailed.fetch_add(1, std::memory_order_relaxed);  // no silent miss
        }
    } catch (...) {
        m_summaryFailed.fetch_add(1, std::memory_order_relaxed);
    }
    return RE::BSEventNotifyControl::kContinue;
}

// ANY thread, UNDER THE EVENT SOURCE'S SPINLOCK: copy, decide, queue. No I/O, no engine calls, no
// lock other than m_sigLock (which is never held across I/O), and nothing may throw out.
RE::BSEventNotifyControl Module7_PapyrusAlerts::ProcessEvent(
    const RE::BSScript::LogEvent* a_event, RE::BSTEventSource<RE::BSScript::LogEvent>*) {
    if (!a_event || !a_event->errorMsg || !enabled()) {
        return RE::BSEventNotifyControl::kContinue;
    }
    m_sinkLive.store(true, std::memory_order_relaxed);  // a real LogEvent: the Open Papyrus tailer stands down
    handle(a_event->severity, a_event->errorMsg);
    return RE::BSEventNotifyControl::kContinue;
}

void Module7_PapyrusAlerts::handle(Severity sev, const char* a_msg) noexcept {
    if (!a_msg || sev == Severity::kInfo || (sev == Severity::kWarning && !m_warnings)) {
        return;
    }
    m_seen.fetch_add(1, std::memory_order_relaxed);
    bool reserved = false;
    try {
        const std::uint64_t now = ::GetTickCount64();
        std::string sig = signature(a_msg);

        std::uint32_t suppressed = 0;
        bool foldOnly = false;
        {
            std::lock_guard lk(m_sigLock);
            if (m_sigs.size() >= kMaxSigs && m_sigs.find(sig) == m_sigs.end()) {
                std::uint64_t lost = 0;
                for (auto& [k, v] : m_sigs) lost += v.suppressed;
                m_foldsLost.fetch_add(lost, std::memory_order_relaxed);
                m_sigs.clear();
            }
            auto& st = m_sigs[sig];
            if (st.windowStart != 0 && now - st.windowStart < m_repeatMs) {
                ++st.suppressed;
                m_folded.fetch_add(1, std::memory_order_relaxed);
                foldOnly = true;
            } else {
                suppressed = st.suppressed;
                st.suppressed = 0;
                st.windowStart = now;
            }
        }
        if (foldOnly) {  // fold-only stretches still get a summary at most once a minute
            std::uint64_t last = m_lastSummary.load(std::memory_order_relaxed);
            if (now - last >= 60'000 && m_lastSummary.compare_exchange_strong(last, now)) {
                if (auto* tq = SKSE::GetTaskInterface()) {
                    tq->AddTask([this]() {
                        try {
                            writeSummary("periodic");
                        } catch (...) {
                            m_summaryFailed.fetch_add(1, std::memory_order_relaxed);
                        }
                    });
                }
            }
            return;
        }

        Breadcrumb b{};  // crash-dump breadcrumb: the last Papyrus errors before a fatal are a lead
        b.tick = now;
        b.threadId = ::GetCurrentThreadId();
        b.kind = static_cast<std::uint16_t>(Crumb::PapyrusError);
        b.flag = static_cast<std::uint16_t>(sev);
        setName(b.name, sig.c_str());
        DiagnosticCore::Get().ring.push(b);

        auto* tasks = SKSE::GetTaskInterface();
        if (!tasks || m_pending.load(std::memory_order_relaxed) >= kMaxPending) {
            m_dropped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        const std::uint64_t loaded = m_loadTick.load(std::memory_order_relaxed);
        const bool afterLoad = loaded != 0;
        const bool notify = m_notify && afterLoad && now - loaded >= m_bootMs;
        std::string msg(a_msg, ::strnlen(a_msg, kMaxMessage));
        const int sevInt = static_cast<int>(sev);
        m_pending.fetch_add(1, std::memory_order_relaxed);
        reserved = true;
        tasks->AddTask([this, now, sevInt, msg = std::move(msg), sig = std::move(sig), suppressed, notify, afterLoad]() {
            try {
                writeRecord(now, sevInt, msg, sig, suppressed, notify, afterLoad);
            } catch (...) {
                m_writeFailed.fetch_add(1, std::memory_order_relaxed);
            }
            m_pending.fetch_sub(1, std::memory_order_relaxed);
        });
    } catch (...) {
        if (reserved) {  // AddTask threw after the slot was reserved: no task will release it
            m_pending.fetch_sub(1, std::memory_order_relaxed);
        }
        m_dropped.fetch_add(1, std::memory_order_relaxed);
    }
    return;
}

bool Module7_PapyrusAlerts::appendLine(const std::string& a_line) {
    std::lock_guard lk(m_ioLock);
    if (m_path.empty()) {
        return false;
    }
    std::ofstream f(m_path, std::ios::app | std::ios::binary);
    if (!f) {
        return false;
    }
    f << a_line;
    f.close();  // per record, so a tailer sees it at once and a crash loses nothing
    return !f.fail();
}

// Main thread (SKSE task): engine reads are safe here.
void Module7_PapyrusAlerts::writeRecord(std::uint64_t a_tick, int a_severity, const std::string& a_msg,
                                        const std::string& a_sig, std::uint32_t a_suppressed, bool a_notify,
                                        bool a_afterLoad) {
    std::string cellEdid;
    std::uint32_t cellId = 0;
    float x = 0, y = 0, z = 0;
    bool havePlayer = false;
    if (auto* pc = RE::PlayerCharacter::GetSingleton()) {
        havePlayer = true;
        const auto pos = pc->GetPosition();
        x = pos.x; y = pos.y; z = pos.z;
        if (auto* cell = pc->GetParentCell()) {
            cellId = cell->GetFormID();
            if (const char* e = cell->GetFormEditorID()) {
                cellEdid = e;
            }
        }
    }
    float gameHours = -1.0f;
    if (auto* cal = RE::Calendar::GetSingleton()) {
        gameHours = cal->GetHoursPassed();
    }
    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    char wall[32];
    {
        Appender a(wall, sizeof(wall));
        auto two = [&](unsigned v) { a.ch(char('0' + v / 10)); a.ch(char('0' + v % 10)); };
        two(st.wHour); a.ch(':'); two(st.wMinute); a.ch(':'); two(st.wSecond);
        a.ch('.'); a.dec(st.wMilliseconds);
        a.finish();
    }

    std::string line = "{\"type\":\"error\",\"tick\":" + std::to_string(a_tick) + ",\"wall\":\"" + wall +
                       "\",\"severity\":\"" + severityName(a_severity) + "\",\"signature\":\"";
    jsonEscape(line, acpToUtf8(a_sig));
    line += "\",\"message\":\"";
    jsonEscape(line, acpToUtf8(a_msg));
    line += "\",\"suppressed\":" + std::to_string(a_suppressed) + ",\"after_load\":" + (a_afterLoad ? "true" : "false");
    if (havePlayer) {
        char form[9];
        Appender f(form, sizeof(form));
        f.hex(cellId, 8);
        f.finish();
        line += ",\"cell\":\"";
        jsonEscape(line, acpToUtf8(cellEdid));
        line += "\",\"cell_form\":\"" + std::string(form) + "\",\"pos\":[" + jsonNum(x) + "," + jsonNum(y) + "," +
                jsonNum(z) + "]";
    }
    line += ",\"game_hours\":" + jsonNum(gameHours) + ",\"notified\":" + (a_notify ? "true" : "false") + "}\n";

    if (appendLine(line)) {
        m_written.fetch_add(1, std::memory_order_relaxed);
    } else {
        m_writeFailed.fetch_add(1, std::memory_order_relaxed);
    }

    if (a_notify) {
        try {  // a HUD failure must not turn a successful append into write_failed
            const std::string hud = "Papyrus " + std::string(severityName(a_severity)) + ": " + firstLine(a_msg, 90);
            RE::DebugNotification(hud.c_str());
        } catch (...) {
        }
    }

    // Durable accounting: a summary at most once a minute, piggybacked on real records, so a
    // clean exit loses at most a minute of counters. Load events and the crash dump also carry them.
    const std::uint64_t t = ::GetTickCount64();
    if (t - m_lastSummary.load(std::memory_order_relaxed) >= 60'000) {
        m_lastSummary.store(t, std::memory_order_relaxed);
        try {  // isolated: a summary failure must not count the record as write_failed
            writeSummary("periodic");
        } catch (...) {
            m_summaryFailed.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

void Module7_PapyrusAlerts::writeSummary(const char* a_reason) {
    std::string line = std::string("{\"type\":\"summary\",\"reason\":\"") + a_reason + "\",\"tick\":" +
                       std::to_string(::GetTickCount64()) +
                       ",\"seen\":" + std::to_string(m_seen.load()) + ",\"written\":" + std::to_string(m_written.load()) +
                       ",\"folded\":" + std::to_string(m_folded.load()) + ",\"folds_lost\":" + std::to_string(m_foldsLost.load()) +
                       ",\"dropped\":" + std::to_string(m_dropped.load()) + ",\"write_failed\":" + std::to_string(m_writeFailed.load()) +
                       ",\"pending\":" + std::to_string(m_pending.load()) +
                       ",\"summary_failed\":" + std::to_string(m_summaryFailed.load()) +
                       ",\"note\":\"folds_lost is a SUBSET of folded; counters are read one by one, so a summary taken "
                       "mid-event can be transiently unbalanced\"}\n";
    if (!appendLine(line)) {
        m_summaryFailed.fetch_add(1, std::memory_order_relaxed);
    }
}

void Module7_PapyrusAlerts::onCrash(EXCEPTION_POINTERS*) noexcept {
    if (!enabled()) {
        return;
    }
    const auto seen = m_seen.load(std::memory_order_relaxed);
    if (!seen) {
        return;
    }
    char buf[256];
    Appender a(buf, sizeof(buf));
    a.str("--- Papyrus: ");
    a.dec(seen);
    a.str(" messages this session, ");
    a.dec(m_written.load(std::memory_order_relaxed));
    a.str(" lines in Miin_papyrus.jsonl, ");
    a.dec(m_dropped.load(std::memory_order_relaxed) + m_foldsLost.load(std::memory_order_relaxed) +
          m_writeFailed.load(std::memory_order_relaxed));
    a.str(" lost, ");
    a.dec(m_pending.load(std::memory_order_relaxed));
    a.str(" not written yet ---");
    a.finish();
    DiagnosticCore::Get().writeLine(buf);
}

} // namespace miin
