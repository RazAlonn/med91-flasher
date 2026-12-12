#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace {

std::string to_lower_ascii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (const char ch : s) {
        const auto uch = static_cast<unsigned char>(ch);
        out.push_back(static_cast<char>(std::tolower(uch)));
    }
    return out;
}

std::string normalize_slashes(std::string s) {
    std::replace(s.begin(), s.end(), '\\', '/');
    return s;
}

bool starts_with(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && s.substr(0, prefix.size()) == prefix;
}

bool contains_token(std::string_view line, std::string_view token) {
    std::size_t pos = 0;
    while ((pos = line.find(token, pos)) != std::string_view::npos) {
        const bool left_ok = (pos == 0) ||
            (!std::isalnum(static_cast<unsigned char>(line[pos - 1])) && line[pos - 1] != '_');
        const std::size_t end = pos + token.size();
        const bool right_ok = (end == line.size()) ||
            (!std::isalnum(static_cast<unsigned char>(line[end])) && line[end] != '_');
        if (left_ok && right_ok) {
            return true;
        }
        pos = end;
    }
    return false;
}

bool parse_include_target(std::string_view line, std::string& out_target) {
    std::size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) {
        ++i;
    }
    if (i >= line.size() || line[i] != '#') {
        return false;
    }
    ++i;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) {
        ++i;
    }
    constexpr std::string_view kInclude = "include";
    if (!starts_with(line.substr(i), kInclude)) {
        return false;
    }
    i += kInclude.size();
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) {
        ++i;
    }
    if (i >= line.size()) {
        return false;
    }
    const char open = line[i];
    if (open != '"' && open != '<') {
        return false;
    }
    const char close = (open == '"') ? '"' : '>';
    const std::size_t start = i + 1;
    const std::size_t end = line.find(close, start);
    if (end == std::string_view::npos) {
        return false;
    }
    out_target = normalize_slashes(std::string{line.substr(start, end - start)});
    return true;
}

bool is_qt_header(std::string_view target) {
    const std::size_t slash = target.find('/');
    const std::string_view first = (slash == std::string_view::npos) ? target : target.substr(0, slash);
    if (first.size() >= 2 && first[0] == 'Q' &&
        (std::isupper(static_cast<unsigned char>(first[1])) != 0 || first[1] == 't')) {
        return true;
    }
    const std::string low = to_lower_ascii(first);
    return low == "qglobal.h" || low == "qobject.h" || low == "qwidget.h" ||
           low == "qstring.h" || low == "qapplication.h" || low == "qmainwindow.h";
}

bool is_os_header(std::string_view target) {
    static const std::set<std::string> kOsHeaders = {
        // Windows / WinUSB
        "windows.h",
        "winsock.h",
        "winsock2.h",
        "ws2tcpip.h",
        "winreg.h",
        "winbase.h",
        "winuser.h",
        "winnt.h",
        "wtypes.h",
        "unknwn.h",
        "objbase.h",
        "ole2.h",
        "setupapi.h",
        "cfgmgr32.h",
        "devpkey.h",
        "initguid.h",
        "winusb.h",
        "usbioctl.h",
        "shellapi.h",
        "shlobj.h",
        "shlwapi.h",
        "tchar.h",
        "process.h",
        "io.h",
        "fcntl.h",
        "direct.h",
        "commctrl.h",
        "dbghelp.h",
        "psapi.h",
        "synchapi.h",
        "processthreadsapi.h",
        "libloaderapi.h",
        // POSIX / Unix
        "unistd.h",
        "termios.h",
        "poll.h",
        "pthread.h",
        "dlfcn.h",
        "dirent.h",
    };
    const std::string low = to_lower_ascii(target);
    if (starts_with(low, "sys/") || starts_with(low, "netinet/") || starts_with(low, "arpa/") ||
        starts_with(low, "iokit/") || starts_with(low, "corefoundation/") || starts_with(low, "mach/")) {
        return true;
    }
    const std::size_t slash = low.rfind('/');
    const std::string base = (slash == std::string::npos) ? low : low.substr(slash + 1);
    return kOsHeaders.find(base) != kOsHeaders.end();
}

bool is_module_allowed(std::string_view from_mod, std::string_view target_mod) {
    if (from_mod == target_mod) {
        return true;
    }
    if (from_mod == "core" || from_mod == "link" || from_mod == "diag") {
        return target_mod == "core" || target_mod == "link" || target_mod == "diag";
    }
    if (from_mod == "faults") {
        return target_mod == "core" || target_mod == "link" || target_mod == "diag";
    }
    if (from_mod == "flash") {
        return target_mod == "core" || target_mod == "link" || target_mod == "diag";
    }
    if (from_mod == "engine") {
        return target_mod != "ui";
    }
    if (from_mod == "ui") {
        return target_mod == "engine";
    }
    return false;
}

std::string strip_line_comment(std::string_view line) {
    const std::size_t pos = line.find("//");
    if (pos == std::string_view::npos) {
        return std::string{line};
    }
    return std::string{line.substr(0, pos)};
}

struct ModuleIndex {
    // Public header filename (e.g. "flasher.hpp") -> owning module name (e.g. "flash").
    std::unordered_map<std::string, std::string> public_header_owner;
    // Set of relative paths inside each module's private/ folder, e.g. "link/private/can_port.hpp".
    std::set<std::string> private_files;
};

std::vector<std::string> check_source_content(
    const std::string& rel_from_src,
    const std::string& content,
    const ModuleIndex& index) {
    std::vector<std::string> violations;

    const std::string norm_rel = normalize_slashes(rel_from_src);
    const std::size_t first_slash = norm_rel.find('/');
    if (first_slash == std::string::npos) {
        return violations;
    }
    const std::string mod = norm_rel.substr(0, first_slash);
    const bool in_link_private = starts_with(norm_rel, "link/private/");

    std::istringstream iss(content);
    std::string line;
    int line_no = 0;
    while (std::getline(iss, line)) {
        ++line_no;
        const std::string code_part = strip_line_comment(line);

        if (contains_token(code_part, "reinterpret_cast")) {
            violations.push_back(
                norm_rel + ":" + std::to_string(line_no) +
                ": reinterpret_cast is forbidden inside src/");
        }

        std::string target;
        if (!parse_include_target(code_part, target)) {
            continue;
        }
        const std::string target_lower = to_lower_ascii(target);

        // 1. Private wall: no file under src/ may include another module's private/ folder.
        if (target_lower.find("private/") != std::string::npos) {
            const bool is_local_private = starts_with(target, "private/") &&
                (target.find("..") == std::string::npos);
            const std::string expected_rel = mod + "/" + target;
            if (!is_local_private || index.private_files.find(expected_rel) == index.private_files.end()) {
                violations.push_back(
                    norm_rel + ":" + std::to_string(line_no) +
                    ": cross-module or unknown private/ include \"" + target + "\"");
            }
        }

        // 2. No Qt outside src/ui/.
        if (mod != "ui" && is_qt_header(target)) {
            violations.push_back(
                norm_rel + ":" + std::to_string(line_no) +
                ": Qt header \"" + target + "\" is forbidden outside src/ui/");
        }

        // 3. No OS / WinUSB / POSIX / IOKit headers outside src/link/private/.
        if (!in_link_private && is_os_header(target)) {
            violations.push_back(
                norm_rel + ":" + std::to_string(line_no) +
                ": OS header \"" + target + "\" is forbidden outside src/link/private/");
        }

        // 3b. openport2 library headers are confined to src/link/private/.
        if (!in_link_private && starts_with(target_lower, "openport2/")) {
            violations.push_back(
                norm_rel + ":" + std::to_string(line_no) +
                ": openport2 header \"" + target + "\" is confined to src/link/private/");
        }

        // 4. nlohmann/json.hpp is private to src/diag/.
        if (mod != "diag" &&
            (target_lower == "json.hpp" || target_lower.find("nlohmann") != std::string::npos)) {
            violations.push_back(
                norm_rel + ":" + std::to_string(line_no) +
                ": nlohmann JSON header \"" + target + "\" is private to src/diag/");
        }

        // 5. Module dependency walls.
        const std::size_t slash = target.find('/');
        if (slash != std::string::npos) {
            const std::string prefix = target.substr(0, slash);
            if (prefix == "core" || prefix == "link" || prefix == "diag" ||
                prefix == "faults" || prefix == "flash" || prefix == "engine" || prefix == "ui") {
                if (!is_module_allowed(mod, prefix)) {
                    violations.push_back(
                        norm_rel + ":" + std::to_string(line_no) +
                        ": module \"" + mod + "\" may not include \"" + target + "\"");
                }
            }
        } else {
            const auto it = index.public_header_owner.find(target);
            if (it != index.public_header_owner.end() && !is_module_allowed(mod, it->second)) {
                violations.push_back(
                    norm_rel + ":" + std::to_string(line_no) +
                    ": module \"" + mod + "\" may not include \"" + target +
                    "\" (owned by \"" + it->second + "\")");
            }
        }
    }

    return violations;
}

bool run_self_tests(const ModuleIndex& real_index) {
    ModuleIndex idx = real_index;
    idx.private_files.insert("flash/private/erase.hpp");
    idx.private_files.insert("link/private/can_port.hpp");

    auto expect_violation = [&](const std::string& rel, const std::string& snippet, const char* label) -> bool {
        const auto v = check_source_content(rel, snippet, idx);
        if (v.empty()) {
            std::cerr << "SELF-TEST FAILED (expected violation): " << label << "\n";
            return false;
        }
        return true;
    };

    auto expect_clean = [&](const std::string& rel, const std::string& snippet, const char* label) -> bool {
        const auto v = check_source_content(rel, snippet, idx);
        if (!v.empty()) {
            std::cerr << "SELF-TEST FAILED (expected clean): " << label << " -> " << v.front() << "\n";
            return false;
        }
        return true;
    };

    bool ok = true;
    ok = expect_violation("engine/engine.cpp", "#include \"../flash/private/erase.hpp\"\n", "cross-module ../private") && ok;
    ok = expect_violation("engine/engine.cpp", "#include \"flash/private/erase.hpp\"\n", "cross-module mod/private") && ok;
    ok = expect_violation("engine/engine.cpp", "#include \"private/erase.hpp\"\n", "foreign private/") && ok;
    ok = expect_clean("flash/flasher.cpp", "#include \"private/erase.hpp\"\n", "own private/") && ok;
    ok = expect_violation("core/result.cpp", "#include <QString>\n", "Qt outside ui") && ok;
    ok = expect_clean("ui/main.cpp", "#include <QMainWindow>\n#include \"engine.hpp\"\n", "Qt + engine.hpp inside ui") && ok;
    ok = expect_violation("flash/flasher.cpp", "#include <Windows.h>\n", "Windows.h outside link/private") && ok;
    ok = expect_violation("link/capture.cpp", "#include <windows.h>\n", "Windows.h in link public cpp") && ok;
    ok = expect_violation("link/capture.cpp", "#include <unistd.h>\n", "POSIX unistd.h outside link/private") && ok;
    ok = expect_violation("engine/engine.cpp", "#include <IOKit/IOKitLib.h>\n", "IOKit outside link/private") && ok;
    ok = expect_violation("core/result.cpp", "#include <winusb.h>\n", "winusb.h outside link/private") && ok;
    ok = expect_violation("engine/engine.cpp", "#include \"openport2/device.hpp\"\n", "openport2 outside link/private") && ok;
    ok = expect_clean("link/private/os_env.cpp", "#include <windows.h>\n", "Windows.h inside link/private") && ok;
    ok = expect_clean("link/private/openport_can_port.cpp", "#include \"openport2/device.hpp\"\n", "openport2 inside link/private") && ok;
    ok = expect_violation("link/private/openport_can_port.cpp", "auto p = reinterpret_cast<void*>(0);\n", "reinterpret_cast forbidden even in link/private") && ok;
    ok = expect_violation("flash/flasher.cpp", "auto p = reinterpret_cast<void*>(0);\n", "reinterpret_cast outside link") && ok;
    ok = expect_violation("ui/main.cpp", "#include \"result.hpp\"\n", "ui including result.hpp") && ok;
    ok = expect_violation("faults/faults.cpp", "#include \"flasher.hpp\"\n", "faults including flasher.hpp") && ok;
    ok = expect_violation("diag/diag.cpp", "#include \"faults.hpp\"\n", "med9read including faults.hpp") && ok;
    ok = expect_violation("engine/engine.cpp", "#include \"faults/private/clear_wire.hpp\"\n", "engine including faults/private") && ok;
    ok = expect_clean("faults/faults.cpp", "#include \"private/clear_wire.hpp\"\n", "faults including own private clear_wire") && ok;
    ok = expect_violation("core/result.cpp", "#include \"json.hpp\"\n", "nlohmann outside diag") && ok;
    ok = expect_clean("diag/diag.cpp", "#include \"json.hpp\"\n", "nlohmann inside diag") && ok;
    return ok;
}

} // namespace

int main() {
    const std::filesystem::path src_root{MED9_SOURCE_DIR "/src"};
    if (!std::filesystem::is_directory(src_root)) {
        std::cerr << "src directory not found: " << src_root.string() << "\n";
        return 1;
    }

    ModuleIndex index;
    std::vector<std::filesystem::path> source_files;

    for (const auto& entry : std::filesystem::recursive_directory_iterator(src_root)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        const std::string ext = to_lower_ascii(entry.path().extension().string());
        if (ext != ".hpp" && ext != ".h" && ext != ".cpp") {
            continue;
        }
        source_files.push_back(entry.path());

        const std::string rel = normalize_slashes(std::filesystem::relative(entry.path(), src_root).string());
        const std::size_t first_slash = rel.find('/');
        if (first_slash == std::string::npos) {
            continue;
        }
        const std::string mod = rel.substr(0, first_slash);
        const std::string rest = rel.substr(first_slash + 1);
        if (starts_with(rest, "private/")) {
            index.private_files.insert(rel);
        } else if (ext == ".hpp" || ext == ".h") {
            index.public_header_owner[entry.path().filename().string()] = mod;
        }
    }

    if (source_files.empty()) {
        std::cerr << "No source files found under " << src_root.string() << "\n";
        return 1;
    }

    if (!run_self_tests(index)) {
        return 1;
    }

    std::vector<std::string> all_violations;
    for (const auto& path : source_files) {
        std::ifstream in(path);
        if (!in) {
            std::cerr << "Failed to open " << path.string() << "\n";
            return 1;
        }
        std::ostringstream ss;
        ss << in.rdbuf();
        const std::string rel = normalize_slashes(std::filesystem::relative(path, src_root).string());
        const auto v = check_source_content(rel, ss.str(), index);
        all_violations.insert(all_violations.end(), v.begin(), v.end());
    }

    if (!all_violations.empty()) {
        for (const auto& msg : all_violations) {
            std::cerr << "BOUNDARY VIOLATION: " << msg << "\n";
        }
        return 1;
    }

    std::printf("private_headers: verified %zu source files cleanly (plus self-tests).\n", source_files.size());
    return 0;
}
