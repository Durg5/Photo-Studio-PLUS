// Offline check of the super debug recorder: what reaches the session log and a photo's report.
//   cl /std:c++20 /EHsc /W4 /I src /I <sdk include> tests/trace_test.cpp src/core/trace.cpp
#include "check.hpp"
#include "core/settings.hpp"
#include "core/trace.hpp"

#include <windows.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

static std::atomic<int> g_on{0};
int core::setting(Setting s) noexcept
{
    return s == Setting::SuperDebug ? g_on.load() : spec(s).def;
}

static std::string slurp(const fs::path& p)
{
    std::ifstream f(p, std::ios::binary);
    std::stringstream s;
    s << f.rdbuf();
    return s.str();
}
static bool has(const std::string& text, const char* what) { return text.find(what) != std::string::npos; }

int main()
{
    const fs::path dir = fs::temp_directory_path() / (L"psp trace test " + std::to_wstring(GetCurrentProcessId()));
    fs::create_directories(dir);
    const fs::path out = dir / L"Super debug";

    // Off: nothing at all, not even the folder.
    core::trace_start(dir.wstring());
    core::trace("nobody reads this");
    core::trace_shot_begin();
    core::trace_shot_end();
    Sleep(250);
    CHECK(!fs::exists(out));

    g_on = 1;
    core::trace("before %d", 1);
    core::trace_state("menu Filter", "%s", "None");
    core::trace_state("menu Filter", "%s", "None");
    core::trace_state("menu Filter", "%s", "Noir");
    core::trace_quiet("camera", "pos %d", 7);

    core::trace_shot_begin();
    CHECK(core::trace_side_path(L" first frame.png").empty()); // no name yet
    core::trace_logged(VISE_LOG_WARN, "careful");
    std::vector<std::thread> many;
    for (int t = 0; t < 4; ++t)
        many.emplace_back([t] {
            for (int i = 0; i < 2000; ++i)
                core::trace("thread %d line %d.", t, i);
        });
    for (auto& t : many)
        t.join();
    const fs::path photo = dir / L"Photo 2026-01-02 03.04.05.678.jpg";
    std::ofstream(photo) << "12345";
    core::trace_photo(photo.wstring());
    CHECK(core::trace_side_path(L" first frame.png") == (out / L"Photo 2026-01-02 03.04.05.678 first frame.png").wstring());
    core::trace_shot_end();
    core::trace("after");

    core::trace_shot_begin(); // one that fails
    core::trace_shot_end();
    core::trace_stop();

    std::string session, report;
    int logs = 0, failed = 0;
    for (const auto& e : fs::directory_iterator(out)) {
        const std::wstring n = e.path().filename().wstring();
        if (n.starts_with(L"Session ")) {
            ++logs;
            session = slurp(e.path());
        }
        failed += n.starts_with(L"No photo ");
    }
    report = slurp(out / L"Photo 2026-01-02 03.04.05.678.txt");
    CHECK(logs == 1 && failed == 1);
    CHECK(has(session, "before 1") && has(session, "after") && has(session, "photo 2 ends"));
    CHECK(!has(session, "nobody reads this") && !has(session, "were lost"));
    CHECK(has(session, "menu Filter: None  ->  Noir"));
    CHECK(session.find("menu Filter: None\n") == session.rfind("menu Filter: None\n"));
    CHECK(has(report, "photo 1 begins") && has(report, "photo 1 ends") && !has(report, "photo 2"));
    CHECK(has(report, "state menu Filter: Noir") && has(report, "state camera: pos 7"));
    CHECK(has(report, "setting photo.format = 0") && has(report, "WARNING careful"));
    CHECK(has(report, "678.jpg, 5 bytes") && !has(report, "before 1") && !has(report, "| after"));
    size_t lines = 0;
    for (size_t at = 0; (at = report.find(" line ", at)) != std::string::npos; ++at)
        ++lines;
    CHECK(lines == 8000);

    fs::remove_all(dir);
    std::printf(g_failed ? "%d checks failed\n" : "trace: all checks passed\n", g_failed);
    return g_failed != 0;
}
