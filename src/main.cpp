#include <iostream>
#include <string>
#include <fstream>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <httplib.h>
#include <cstdio>
#include <memory>
#include <array>
#include <dlfcn.h>
#include <vector>
#include <cstdlib>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <system_error>
#include <thread>
#include <regex>
#include <csignal>
#include <unistd.h>
#include <sys/wait.h>
#include <random>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <mutex>
#include <iomanip>
#include <deque>
#include <termios.h>
#include <map>
#include <ctime>
#include <cerrno>
#include <atomic>
#include <limits>
#include <fnmatch.h>
#include <set>
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#include <cstdint>

using json = nlohmann::json;
namespace fs = std::filesystem;

static constexpr const char* DIBS_VERSION = "1.3.7";

// ============================================================================
// Extensions
// ============================================================================

struct Extension {
    std::string name;
    std::string description;
    const char* (*exec)(const char* args_json) = nullptr;
    void* handle = nullptr;
    std::string source;   // path of the .so file in the extensions folder
    long long stamp = 0;  // modification time of that file when it was loaded
};

// Extensions can now appear, change and disappear while Dibs runs, so every access goes through ext_mutex.
static std::mutex ext_mutex;
static std::vector<Extension> loaded_extensions;

static std::vector<Extension> extensions_snapshot() {
    std::lock_guard<std::mutex> lock(ext_mutex);
    return loaded_extensions;
}

static long long file_stamp(const fs::path& p) {
    std::error_code ec;
    const auto t = fs::last_write_time(p, ec);
    if (ec) return 0;
    return static_cast<long long>(t.time_since_epoch().count());
}

static std::string shell_quote(const std::string& value) {
    std::string out = "'";
    for (char c : value) { if (c == '\'') out += "'\\''"; else out += c; }
    out += "'";
    return out;
}

// Extensions are native code executed inside Dibs. Only load source/binaries from
// a real, non-symlink directory that is not writable by group/other users.
static bool secure_extensions_directory(const fs::path& dir) {
    struct stat st{};
    if (::lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || S_ISLNK(st.st_mode)) return false;
    return (st.st_mode & 0022) == 0;
}

static bool secure_extension_file(const fs::path& path) {
    struct stat st{};
    if (::lstat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || S_ISLNK(st.st_mode)) return false;
    return (st.st_mode & 0022) == 0;
}

static bool valid_tool_name(const std::string& name) {
    if (name.empty()) return false;
    return std::all_of(name.begin(), name.end(), [](unsigned char c) {
        return std::islower(c) || std::isdigit(c) || c == '_' || c == '-';
    });
}

// A file that failed to compile is not retried until it changes (the watcher scans every few seconds).
static std::map<std::string, long long> failed_builds;

static void auto_compile_extensions(const fs::path& dir, bool quiet = false) {
    if (!secure_extensions_directory(dir)) {
        std::cerr << "[Dibs] Refusing extensions directory: unsafe permissions or symlink." << std::endl;
        return;
    }
    const char* compiler_env = std::getenv("DIBS_CXX");
    const std::string compiler = (compiler_env && *compiler_env) ? compiler_env : "clang++";
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (ec) continue;
        if (entry.path().extension() != ".cpp" || !secure_extension_file(entry.path())) continue;
        const fs::path cpp_path = entry.path();
        fs::path so_path = cpp_path; so_path.replace_extension(".so");
        bool needs_build = !fs::exists(so_path);
        if (!needs_build) {
            const auto cpp_time = fs::last_write_time(cpp_path, ec);
            if (ec) { ec.clear(); needs_build = true; }
            else {
                const auto so_time = fs::last_write_time(so_path, ec);
                if (ec) { ec.clear(); needs_build = true; }
                else needs_build = cpp_time > so_time;
            }
        }
        if (!needs_build) {
            if (!quiet) std::cerr << "[Dibs] Extension up to date: " << cpp_path.filename().string() << std::endl;
            continue;
        }
        {
            const auto bad = failed_builds.find(cpp_path.string());
            if (bad != failed_builds.end() && bad->second == file_stamp(cpp_path)) continue;
        }
        fs::path temp_so = so_path; temp_so += ".tmp";
        std::cerr << "[Dibs] Compiling: " << cpp_path.filename().string() << "..." << std::endl;
        const std::string command = shell_quote(compiler) + " -std=c++17 -shared -fPIC -O2 " +
                                    shell_quote(cpp_path.string()) + " -o " + shell_quote(temp_so.string()) + " 2>&1";
        const int status = std::system(command.c_str());
        if (status == 0 && fs::exists(temp_so)) {
            fs::rename(temp_so, so_path, ec);
            if (ec) {
                ec.clear(); fs::remove(so_path, ec); ec.clear();
                fs::rename(temp_so, so_path, ec);
            }
            if (ec) { std::cerr << "[Dibs] Could not install." << std::endl; fs::remove(temp_so, ec); }
            else std::cerr << "[Dibs] Compiled: " << cpp_path.filename().string() << std::endl;
        } else {
            std::cerr << "[Dibs] Compilation failed for " << cpp_path.filename().string() << std::endl;
            failed_builds[cpp_path.string()] = file_stamp(cpp_path);
            fs::remove(temp_so, ec);
        }
    }
}

static fs::path dibs_home();

// Default: the "extensions" folder next to the build folder, wherever Dibs is started from.
static fs::path extensions_dir() {
    const char* custom_dir = std::getenv("DIBS_EXTENSIONS_DIR");
    if (custom_dir && *custom_dir) return fs::path(custom_dir);
    std::error_code ec;
    const fs::path exe = fs::read_symlink("/proc/self/exe", ec);
    if (!ec) {
        const fs::path guess = exe.parent_path().parent_path() / "extensions";
        if (fs::is_directory(guess, ec)) return guess;
        // Installed as a package (<prefix>/bin/dibs): keep your own extensions in ~/.dibs/extensions
        // and copy the bundled ones (<prefix>/share/dibs/extensions) there on first run.
        const fs::path bundled = exe.parent_path().parent_path() / "share" / "dibs" / "extensions";
        if (fs::is_directory(bundled, ec)) {
            const fs::path user_dir = dibs_home() / "extensions";
            if (!fs::exists(user_dir, ec)) {
                fs::create_directories(user_dir, ec);
                for (const auto& entry : fs::directory_iterator(bundled, ec)) {
                    if (entry.is_regular_file(ec) && entry.path().extension() == ".cpp")
                        fs::copy_file(entry.path(), user_dir / entry.path().filename(), ec);
                }
            }
            return user_dir;
        }
    }
    return fs::path("../extensions");
}

// A .so that could not be loaded is not retried until the file changes.
static std::map<std::string, long long> bad_loads;

// Loads new or changed .so files and forgets removed ones. Safe to call while Dibs is serving.
static bool scan_extensions(const fs::path& dir) {
    if (!secure_extensions_directory(dir)) {
        std::cerr << "[Dibs] Refusing to load extensions from an unsafe directory." << std::endl;
        std::lock_guard<std::mutex> lock(ext_mutex);
        loaded_extensions.clear();
        return false;
    }
    std::error_code ec;
    bool changed = false;
    std::vector<fs::path> sos;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (ec) break;
        if (entry.path().extension() == ".so" && secure_extension_file(entry.path())) sos.push_back(entry.path());
    }
    {
        std::lock_guard<std::mutex> lock(ext_mutex);
        for (auto it = loaded_extensions.begin(); it != loaded_extensions.end();) {
            if (!secure_extension_file(it->source)) {
                std::cerr << "[Dibs] Extension removed or rejected as unsafe: " << it->name << std::endl;
                it = loaded_extensions.erase(it);  // the library stays loaded on purpose: a call may still be running
                changed = true;
            } else ++it;
        }
    }
    for (const auto& so : sos) {
        const std::string src = so.string();
        const long long stamp = file_stamp(so);
        {
            std::lock_guard<std::mutex> lock(ext_mutex);
            bool same = false;
            for (const auto& e : loaded_extensions) if (e.source == src && e.stamp == stamp) { same = true; break; }
            if (same) continue;
        }
        const auto bad = bad_loads.find(src);
        if (bad != bad_loads.end() && bad->second == stamp) continue;

        // dlopen hands back the old library for a path it already loaded, so load a uniquely named copy.
        const fs::path cache = dibs_home() / "ext-cache";
        fs::create_directories(cache, ec);
        if (ec) continue;
        struct stat cache_st{};
        if (::lstat(cache.c_str(), &cache_st) != 0 || !S_ISDIR(cache_st.st_mode) || S_ISLNK(cache_st.st_mode)) continue;
        if (::chmod(cache.c_str(), 0700) != 0) continue;
        if (::lstat(cache.c_str(), &cache_st) != 0 || !S_ISDIR(cache_st.st_mode) || S_ISLNK(cache_st.st_mode) ||
            (cache_st.st_mode & 0077) != 0) continue;
        const fs::path copy = cache / (so.stem().string() + "-" + std::to_string(stamp) + ".so");
        fs::remove(copy, ec);
        ec.clear();
        fs::copy_file(so, copy, ec);
        if (ec) { ec.clear(); continue; }
        dlerror();
        void* handle = dlopen(copy.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!handle) {
            const char* why = dlerror();
            std::cerr << "[Dibs] Could not load " << so.filename().string() << ": " << (why ? why : "unknown error") << std::endl;
            bad_loads[src] = stamp;
            continue;
        }
        using name_fn_t = const char* (*)();
        using desc_fn_t = const char* (*)();
        using exec_fn_t = const char* (*)(const char*);
        auto name_fn = reinterpret_cast<name_fn_t>(dlsym(handle, "dibs_extension_name"));
        auto desc_fn = reinterpret_cast<desc_fn_t>(dlsym(handle, "dibs_extension_desc"));
        auto exec_fn = reinterpret_cast<exec_fn_t>(dlsym(handle, "dibs_extension_exec"));
        std::string name, description;
        bool ok = name_fn && desc_fn && exec_fn;
        if (ok) {
            try {
                const char* n = name_fn();
                const char* d = desc_fn();
                if (n && d) { name = n; description = d; ok = valid_tool_name(name); }
                else ok = false;
            } catch (...) { ok = false; }
        }
        if (!ok) { dlclose(handle); bad_loads[src] = stamp; continue; }

        std::string verb = "Loaded";
        {
            std::lock_guard<std::mutex> lock(ext_mutex);
            bool duplicate = false, replaced = false;
            for (const auto& e : loaded_extensions) if (e.source != src && e.name == name) duplicate = true;
            if (duplicate) {
                std::cerr << "[Dibs] Skipped " << so.filename().string() << ": tool name '" << name << "' is already used." << std::endl;
                dlclose(handle);
                bad_loads[src] = stamp;
                continue;
            }
            Extension fresh{name, description, exec_fn, handle, src, stamp};
            for (auto& e : loaded_extensions) {
                if (e.source == src) { e = fresh; replaced = true; break; }  // the old library stays loaded on purpose
            }
            if (replaced) verb = "Reloaded"; else loaded_extensions.push_back(fresh);
        }
        changed = true;
        std::cerr << "[Dibs] " << verb << " extension: " << name << std::endl;
    }
    return changed;
}

static std::atomic<bool> ext_rescan_now{false};

// Runs for the whole life of Dibs: builds and loads extensions that appear or change, without a restart.
// The AI sees a new tool the next time it asks for the tool list.
static void extension_watcher(fs::path dir) {
    for (;;) {
        for (int i = 0; i < 6 && !ext_rescan_now.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(500));
        ext_rescan_now = false;
        try {
            std::error_code ec;
            if (!fs::is_directory(dir, ec)) continue;
            auto_compile_extensions(dir, true);
            scan_extensions(dir);
        } catch (...) {}
    }
}

static void load_extensions() {
    const fs::path dir = extensions_dir();
    std::error_code ec;
    fs::remove_all(dibs_home() / "ext-cache", ec);
    if (fs::is_directory(dir, ec)) {
        auto_compile_extensions(dir);
        scan_extensions(dir);
    }
    std::thread(extension_watcher, dir).detach();
}

// ============================================================================
// Built-in tools
// ============================================================================

// Keeps at most a UTF-8 safe prefix of `s` with `max` bytes.
static std::string truncate_utf8(const std::string& s, size_t max) {
    if (s.size() <= max) return s;
    size_t n = max;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
    return s.substr(0, n);
}

// Very long command output is shortened: the first 10 KB and the last 30 KB are kept.
static std::string exec_command(const std::string& cmd) {
    constexpr size_t HEAD = 10000, TAIL = 30000;
    std::array<char, 512> buffer{};
    std::string head, tail;
    size_t total = 0;
    const std::string full_cmd = "timeout 60s sh -c " + shell_quote(cmd) + " 2>&1";
    std::shared_ptr<FILE> pipe(popen(full_cmd.c_str(), "r"), pclose);
    if (!pipe) return "Error: Failed to run command.";
    while (fgets(buffer.data(), static_cast<int>(buffer.size()), pipe.get())) {
        const size_t n = std::strlen(buffer.data());
        total += n;
        size_t used = 0;
        if (head.size() < HEAD) { used = std::min(n, HEAD - head.size()); head.append(buffer.data(), used); }
        if (used < n) {
            tail.append(buffer.data() + used, n - used);
            if (tail.size() > TAIL * 2) tail.erase(0, tail.size() - TAIL);
        }
    }
    if (total == 0) return "Command executed (no output).";
    if (tail.size() > TAIL) tail.erase(0, tail.size() - TAIL);
    const size_t omitted = total - head.size() - tail.size();
    if (omitted == 0) return head + tail;
    return head + "\n[... " + std::to_string(omitted) + " bytes of output omitted. For big output use start_job or redirect to a file, "
           "then read_file with start_line/end_line ...]\n" + tail;
}

static bool send_notification(const std::string& title, const std::string& message, std::string& err) {
    const std::string cmd = "timeout 15s termux-notification --title " + shell_quote(truncate_utf8(title, 120)) +
                            " --content " + shell_quote(truncate_utf8(message, 500)) + " >/dev/null 2>&1";
    if (std::system(cmd.c_str()) == 0) return true;
    err = "termux-notification failed. Install the Termux:API app and run: pkg install termux-api";
    return false;
}

static std::string read_file(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) return "Error: Could not open file.";
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

static std::string write_file(const std::string& path, const std::string& content) {
    std::ofstream file(path, std::ios::binary);
    if (!file.is_open()) return "Error: Could not write to file.";
    file << content;
    if (!file.good()) return "Error: Failed while writing file.";
    return "File written successfully.";
}

static std::string list_dir(const std::string& path) {
    std::string result;
    try {
        for (const auto& entry : fs::directory_iterator(path))
            result += entry.path().filename().string() + "\n";
        return result.empty() ? "Directory is empty." : result;
    } catch (const std::exception& e) { return "Error: " + std::string(e.what()); }
}

static std::string read_file_range(const std::string& path, long long start_line, long long end_line, size_t max_chars) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return "Error: Could not open file.";

    if (start_line <= 0 && end_line <= 0) {
        std::string data(max_chars + 1, '\0');
        in.read(&data[0], static_cast<std::streamsize>(data.size()));
        const size_t got = static_cast<size_t>(in.gcount());
        if (got <= max_chars) { data.resize(got); return data; }
        data.resize(max_chars);
        data = truncate_utf8(data, max_chars);
        std::error_code ec;
        const auto size = fs::file_size(path, ec);
        const std::string of = ec ? std::string() : " of " + std::to_string(static_cast<unsigned long long>(size));
        return data + "\n[... truncated at " + std::to_string(max_chars) + " bytes" + of +
               ". Use start_line/end_line to read the rest ...]";
    }

    if (start_line < 1) start_line = 1;
    if (end_line > 0 && end_line < start_line) return "Error: end_line must be >= start_line.";
    const long long last = end_line > 0 ? end_line : std::numeric_limits<long long>::max();
    std::string out, line;
    long long n = 0, first = 0, shown_last = 0;
    bool capped = false;
    while (std::getline(in, line)) {
        ++n;
        if (n < start_line || n > last || capped) continue;
        if (out.empty() && line.size() > max_chars) line = truncate_utf8(line, max_chars) + " [line truncated]";
        if (!out.empty() && out.size() + line.size() + 1 > max_chars) { capped = true; continue; }
        out += line; out += '\n';
        if (!first) first = n;
        shown_last = n;
    }
    if (!first) return "Error: start_line " + std::to_string(start_line) + " is past the end of the file (" + std::to_string(n) + " lines).";
    std::string header = "[lines " + std::to_string(first) + "-" + std::to_string(shown_last) + " of " + std::to_string(n);
    if (capped) header += "; output limit reached, continue with start_line=" + std::to_string(shown_last + 1);
    return header + "]\n" + out;
}

static std::string edit_file(const json& args, bool& is_error) {
    if (!args.contains("path") || !args["path"].is_string() || !args.contains("old_str") || !args["old_str"].is_string() ||
        !args.contains("new_str") || !args["new_str"].is_string()) {
        is_error = true; return "Error: 'path', 'old_str' and 'new_str' (strings) are required.";
    }
    const std::string path = args["path"].get<std::string>();
    const std::string old_str = args["old_str"].get<std::string>();
    const std::string new_str = args["new_str"].get<std::string>();
    const bool replace_all = args.contains("replace_all") && args["replace_all"].is_boolean() && args["replace_all"].get<bool>();
    if (old_str.empty()) { is_error = true; return "Error: old_str must not be empty."; }
    if (old_str == new_str) { is_error = true; return "Error: old_str and new_str are identical, nothing to change."; }

    std::error_code ec;
    const fs::path real = fs::canonical(path, ec);
    const std::string target = ec ? path : real.string();

    std::string data;
    {
        std::ifstream in(target, std::ios::binary);
        if (!in.is_open()) { is_error = true; return "Error: Could not open file."; }
        data.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }

    size_t count = 0;
    for (size_t pos = data.find(old_str); pos != std::string::npos; pos = data.find(old_str, pos + old_str.size())) ++count;
    if (count == 0) {
        is_error = true;
        return "Error: old_str was not found. Check spaces/indentation, or read the file again (read_file with start_line/end_line).";
    }
    if (count > 1 && !replace_all) {
        is_error = true;
        return "Error: old_str appears " + std::to_string(count) + " times. Add more surrounding text so it is unique, or set replace_all=true.";
    }

    const size_t first_hit = data.find(old_str);
    const long long line_no = 1 + std::count(data.begin(), data.begin() + static_cast<std::ptrdiff_t>(first_hit), '\n');
    std::string out;
    out.reserve(data.size() + new_str.size());
    size_t pos = 0, hit;
    while ((hit = data.find(old_str, pos)) != std::string::npos) {
        out.append(data, pos, hit - pos);
        out += new_str;
        pos = hit + old_str.size();
        if (!replace_all) break;
    }
    out.append(data, pos, std::string::npos);

    struct stat st{};
    const bool have_mode = ::stat(target.c_str(), &st) == 0;
    std::string tmp_template = target + ".dibs-tmp-XXXXXX";
    std::vector<char> tmp_name(tmp_template.begin(), tmp_template.end());
    tmp_name.push_back('\0');
    const int tmp_fd = ::mkstemp(tmp_name.data());
    if (tmp_fd < 0) { is_error = true; return "Error: Could not write next to the file (permission?)."; }
    const std::string tmp(tmp_name.data());
    if (have_mode) ::fchmod(tmp_fd, st.st_mode & 07777);
    size_t written = 0;
    bool write_ok = true;
    while (written < out.size()) {
        const ssize_t n = ::write(tmp_fd, out.data() + written, out.size() - written);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { write_ok = false; break; }
        written += static_cast<size_t>(n);
    }
    if (write_ok && ::fsync(tmp_fd) != 0) write_ok = false;
    if (::close(tmp_fd) != 0) write_ok = false;
    if (!write_ok) {
        std::remove(tmp.c_str());
        is_error = true; return "Error: Failed while writing file.";
    }
    if (std::rename(tmp.c_str(), target.c_str()) != 0) {
        std::remove(tmp.c_str());
        is_error = true; return "Error: Could not replace the file.";
    }
    return "Edited " + path + " (first change at line " + std::to_string(line_no) + "): " +
           std::to_string(replace_all ? count : 1) + " replacement(s).";
}

// Parse the debug_binary "args" string as ordinary command-line words.
// Quotes and backslash escapes are supported; shell expansion/operators are not.
static bool split_debug_args(const std::string& input, std::vector<std::string>& output) {
    if (input.size() > 65536) return false;
    std::string current;
    bool single = false, dbl = false, escaped = false, started = false;
    for (char ch : input) {
        if (escaped) { current += ch; escaped = false; started = true; continue; }
        if (ch == '\\' && !single) { escaped = true; started = true; continue; }
        if (ch == '\'' && !dbl) { single = !single; started = true; continue; }
        if (ch == '"' && !single) { dbl = !dbl; started = true; continue; }
        if (std::isspace(static_cast<unsigned char>(ch)) && !single && !dbl) {
            if (started) { output.push_back(current); current.clear(); started = false; }
            continue;
        }
        current += ch;
        started = true;
    }
    if (escaped || single || dbl) return false;
    if (started) output.push_back(current);
    return output.size() <= 256;
}

static std::string debug_binary(const std::string& binary_path, const std::string& raw_args) {
    if (binary_path.empty() || binary_path.size() > 4096)
        return "Error: invalid binary_path.";
    std::vector<std::string> args;
    if (!split_debug_args(raw_args, args))
        return "Error: invalid args (unclosed quote, trailing escape, or too many arguments).";
    std::string command = "gdb -batch -ex run -ex bt --args " + shell_quote(binary_path);
    for (const auto& arg : args) command += " " + shell_quote(arg);
    return exec_command(command);
}

static std::string find_files(const std::string& root, const std::string& pattern, long long max_depth, long long max_results) {
    std::error_code ec;
    const fs::path base(root.empty() ? "." : root);
    if (!fs::is_directory(base, ec)) return "Error: not a directory: " + base.string();
    const auto lower = [](std::string v) {
        std::transform(v.begin(), v.end(), v.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return v;
    };
    const std::string pat = lower(pattern.empty() ? "*" : pattern);
    const bool match_path = pat.find('/') != std::string::npos;
    if (max_depth < 1) max_depth = 10;
    if (max_results < 1) max_results = 200;
    if (max_results > 2000) max_results = 2000;

    std::string out;
    long long found = 0;
    bool truncated = false;
    fs::recursive_directory_iterator it(base, fs::directory_options::skip_permission_denied, ec), end;
    if (ec) return "Error: " + ec.message();
    while (it != end) {
        if (it.depth() + 1 >= max_depth) it.disable_recursion_pending();
        const fs::path& p = it->path();
        const std::string rel = p.lexically_relative(base).string();
        const std::string subject = lower(match_path ? rel : p.filename().string());
        if (fnmatch(pat.c_str(), subject.c_str(), 0) == 0) {
            if (found >= max_results) { truncated = true; break; }
            std::error_code ec2;
            out += rel + (it->is_directory(ec2) ? "/" : "") + "\n";
            ++found;
        }
        it.increment(ec);
        if (ec) break;
    }
    if (out.empty()) return "No matches.";
    if (truncated) out += "[... more matches exist; narrow the pattern or raise max_results ...]\n";
    return out;
}

static bool public_fetch_address(const sockaddr* address) {
    if (!address) return false;
    if (address->sa_family == AF_INET) {
        const auto* a = reinterpret_cast<const sockaddr_in*>(address);
        const uint32_t ip = ntohl(a->sin_addr.s_addr);
        const unsigned int first = (ip >> 24) & 0xff;
        const unsigned int second = (ip >> 16) & 0xff;
        if (first == 0 || first == 10 || first == 127 || first >= 224) return false;
        if (first == 100 && second >= 64 && second <= 127) return false;
        if (first == 169 && second == 254) return false;
        if (first == 172 && second >= 16 && second <= 31) return false;
        if (first == 192 && (second == 0 || second == 168)) return false;
        if (first == 198 && (second == 18 || second == 19 || second == 51)) return false;
        if (first == 203 && second == 0) return false;
        return true;
    }
    if (address->sa_family == AF_INET6) {
        const auto* a = reinterpret_cast<const sockaddr_in6*>(address);
        const unsigned char* b = a->sin6_addr.s6_addr;
        static const unsigned char zero[16] = {};
        if (std::memcmp(b, zero, 16) == 0) return false; // unspecified
        static const unsigned char loopback[16] = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1};
        if (std::memcmp(b, loopback, 16) == 0) return false;
        // IPv4-mapped IPv6: apply the IPv4 policy to the mapped address.
        static const unsigned char mapped_prefix[12] = {0,0,0,0,0,0,0,0,0,0,0xff,0xff};
        if (std::memcmp(b, mapped_prefix, 12) == 0) {
            sockaddr_in v4{}; v4.sin_family = AF_INET;
            std::memcpy(&v4.sin_addr, b + 12, 4);
            return public_fetch_address(reinterpret_cast<const sockaddr*>(&v4));
        }
        // Reject IPv4-compatible, local-use, link-local, multicast and
        // transition addresses that can tunnel to otherwise-private targets.
        if (std::memcmp(b, zero, 12) == 0) return false;
        if ((b[0] & 0xfe) == 0xfc) return false; // unique-local
        if (b[0] == 0xfe && (b[1] & 0xc0) == 0x80) return false; // link-local
        if (b[0] == 0xff) return false; // multicast
        if (b[0] == 0x20 && b[1] == 0x02) return false; // 6to4
        if (b[0] == 0x00 && b[1] == 0x64 && b[2] == 0xff && b[3] == 0x9b) return false; // NAT64
        // Documentation-only and special-purpose IPv6 ranges.
        if (b[0] == 0x20 && b[1] == 0x01 &&
            (b[2] == 0x0d || (b[2] == 0x00 && b[3] <= 0x01))) return false;
        return true;
    }
    return false;
}

static bool fetch_host_is_public(const std::string& authority) {
    std::string host = authority;
    if (host.empty() || host.find('@') != std::string::npos) return false; // no URL credentials
    if (host.front() == '[') {
        const size_t close = host.find(']');
        if (close == std::string::npos) return false;
        host = host.substr(1, close - 1);
    } else {
        const size_t first_colon = host.find(':');
        const size_t last_colon = host.rfind(':');
        if (first_colon != std::string::npos && first_colon == last_colon) {
            const std::string port = host.substr(last_colon + 1);
            if (!port.empty() && std::all_of(port.begin(), port.end(), [](unsigned char c) { return std::isdigit(c); }))
                host.resize(last_colon);
        }
    }
    if (host.empty()) return false;
    std::string lowered = host;
    std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const auto has_suffix = [](const std::string& value, const std::string& suffix) {
        return value.size() >= suffix.size() &&
               value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
    };
    if (lowered == "localhost" || has_suffix(lowered, ".localhost") ||
        has_suffix(lowered, ".local") || has_suffix(lowered, ".internal") ||
        lowered == "metadata.google.internal") return false;

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* results = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &results) != 0 || !results) return false;
    bool found = false, safe = true;
    for (addrinfo* it = results; it; it = it->ai_next) {
        found = true;
        if (!public_fetch_address(it->ai_addr)) { safe = false; break; }
    }
    freeaddrinfo(results);
    return found && safe;
}

static std::string fetch_url(const std::string& url) {
    std::string protocol;
    if (url.rfind("https://", 0) == 0) protocol = "https://";
    else if (url.rfind("http://", 0) == 0) protocol = "http://";
    else return "Error: only HTTP and HTTPS URLs are allowed.";

    std::string rest = url.substr(protocol.size());
    const size_t fragment = rest.find('#');
    if (fragment != std::string::npos) rest.resize(fragment);
    const size_t path_pos = rest.find_first_of("/?");
    std::string authority = path_pos == std::string::npos ? rest : rest.substr(0, path_pos);
    std::string path = path_pos == std::string::npos ? "/" : rest.substr(path_pos);
    if (!path.empty() && path[0] == '?') path = "/" + path;
    if (authority.empty() || !fetch_host_is_public(authority))
        return "Error: URL host is invalid or resolves to a private/reserved network address.";

    httplib::Client cli(protocol + authority);
    cli.set_connection_timeout(5, 0);
    cli.set_read_timeout(10, 0);
    cli.set_write_timeout(10, 0);
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
    cli.enable_server_certificate_verification(true);
#else
    if (protocol == "https://") return "Error: this build of Dibs has no HTTPS support (install OpenSSL and rebuild).";
#endif
    // cpp-httplib applies set_payload_max_length() to Server, not Client.
    // Use a bounded response receiver so oversized remote bodies are stopped
    // while downloading instead of being buffered without a limit.
    std::string response_body;
    bool response_too_large = false;
    auto res = cli.Get(path.c_str(), httplib::Headers{},
        [&](const char* data, size_t data_length) {
            constexpr size_t MAX_RESPONSE = 4 * 1024 * 1024;
            if (data_length > MAX_RESPONSE - response_body.size()) {
                response_too_large = true;
                return false;
            }
            response_body.append(data, data_length);
            return true;
        });
    if (response_too_large) return "Error: URL response exceeds the 4 MiB limit.";
    if (res && res->status == 200) return response_body;
    return "Error: Failed to fetch URL.";
}

// ============================================================================
// Background jobs
// ============================================================================

static fs::path dibs_home();
static bool write_private_file(const fs::path& p, const std::string& data);

struct Job {
    int id = 0;
    std::string command, cwd;
    pid_t pid = -1;
    std::string state = "running";
    int exit_code = -1, term_signal = 0;
    long long started = 0, ended = 0;
    bool stop_requested = false;
    int notify = -1;  // -1 = auto (only jobs that ran 30s+), 0 = never, 1 = always
};

static std::mutex jobs_mutex;
static std::map<int, Job> jobs;
static int next_job_id = 1;
static const size_t MAX_RUNNING_JOBS = 16;

static long long unix_now() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

static fs::path jobs_dir() { return dibs_home() / "jobs"; }
static fs::path job_log_path(int id) { return jobs_dir() / (std::to_string(id) + ".log"); }
static fs::path job_meta_path(int id) { return jobs_dir() / (std::to_string(id) + ".json"); }

static std::string format_duration(long long s) {
    if (s < 0) s = 0;
    const long long h = s / 3600, m = (s % 3600) / 60, sec = s % 60;
    std::string out;
    if (h) out += std::to_string(h) + "h ";
    if (h || m) out += std::to_string(m) + "m ";
    out += std::to_string(sec) + "s";
    return out;
}

static std::string format_time(long long t) {
    std::time_t tt = static_cast<std::time_t>(t);
    std::tm tmv{}; localtime_r(&tt, &tmv);
    char buf[32]; std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tmv);
    return buf;
}

static json job_to_json(const Job& j) {
    return {{"id", j.id}, {"command", j.command}, {"cwd", j.cwd}, {"pid", j.pid}, {"state", j.state},
            {"exit_code", j.exit_code}, {"signal", j.term_signal}, {"started", j.started}, {"ended", j.ended},
            {"stop_requested", j.stop_requested}};
}

static void save_job_meta(const Job& j) {
    write_private_file(job_meta_path(j.id), job_to_json(j).dump() + "\n");
}

static bool get_job_id(const json& args, int& id) {
    try {
        if (!args.contains("id")) return false;
        if (args["id"].is_number_integer()) { id = args["id"].get<int>(); return true; }
        if (args["id"].is_string()) { id = std::stoi(args["id"].get<std::string>()); return true; }
    } catch (...) {}
    return false;
}

static long long get_int_arg(const json& args, const char* key, long long def) {
    try {
        if (!args.contains(key)) return def;
        if (args[key].is_number()) return args[key].get<long long>();
        if (args[key].is_string()) return std::stoll(args[key].get<std::string>());
    } catch (...) {}
    return def;
}

static void watch_child(int id, pid_t pid, int notify_mode) {
    std::thread([id, pid, notify_mode]() {
        int status = 0; pid_t r;
        do { r = waitpid(pid, &status, 0); } while (r < 0 && errno == EINTR);
        std::string command, state;
        int exit_code = -1;
        long long duration = 0;
        {
            std::lock_guard<std::mutex> lock(jobs_mutex);
            auto it = jobs.find(id);
            if (it == jobs.end()) return;
            Job& j = it->second;
            j.ended = unix_now();
            if (r < 0) j.state = "lost";
            else if (WIFEXITED(status)) { j.state = "exited"; j.exit_code = WEXITSTATUS(status); }
            else if (WIFSIGNALED(status)) { j.term_signal = WTERMSIG(status); j.state = j.stop_requested ? "stopped" : "signaled"; }
            else j.state = "lost";
            save_job_meta(j);
            command = j.command; state = j.state; exit_code = j.exit_code; duration = j.ended - j.started;
        }
        // Phone notification when a job ends (outside the lock: it can take a few seconds).
        if (notify_mode == 0 || state == "stopped") return;
        if (notify_mode < 0 && duration < 30) return;
        const bool ok = (state == "exited" && exit_code == 0);
        std::string detail = ok ? "finished" : (state == "exited" ? "failed (exit " + std::to_string(exit_code) + ")" : state);
        std::string err;
        send_notification(std::string("Dibs: job ") + std::to_string(id) + " " + (ok ? "done" : "problem"),
                          truncate_utf8(command, 80) + "\n" + detail + " after " + format_duration(duration), err);
    }).detach();
}

static void watch_adopted(int id, pid_t pid) {
    std::thread([id, pid]() {
        while (kill(-pid, 0) == 0 || errno == EPERM) std::this_thread::sleep_for(std::chrono::seconds(2));
        std::lock_guard<std::mutex> lock(jobs_mutex);
        auto it = jobs.find(id);
        if (it == jobs.end()) return;
        it->second.state = "lost";
        it->second.ended = unix_now();
        save_job_meta(it->second);
    }).detach();
}

static void jobs_init() {
    std::error_code ec;
    fs::create_directories(jobs_dir(), ec);
    chmod(jobs_dir().c_str(), 0700);
    const long long cutoff = unix_now() - 7 * 24 * 3600;
    std::lock_guard<std::mutex> lock(jobs_mutex);
    for (const auto& entry : fs::directory_iterator(jobs_dir(), ec)) {
        if (ec) break;
        if (!entry.is_regular_file() || entry.path().extension() != ".json") continue;
        try {
            std::ifstream in(entry.path());
            const json m = json::parse(in);
            Job j;
            j.id = m.value("id", 0);
            if (j.id <= 0) continue;
            j.command = m.value("command", "");
            j.cwd = m.value("cwd", "");
            j.pid = m.value("pid", -1);
            j.state = m.value("state", "lost");
            j.exit_code = m.value("exit_code", -1);
            j.term_signal = m.value("signal", 0);
            j.started = m.value("started", 0LL);
            j.ended = m.value("ended", 0LL);
            j.stop_requested = m.value("stop_requested", false);
            next_job_id = std::max(next_job_id, j.id + 1);
            if (j.state != "running" && j.ended > 0 && j.ended < cutoff) {
                std::error_code rec;
                fs::remove(job_meta_path(j.id), rec);
                fs::remove(job_log_path(j.id), rec);
                continue;
            }
            if (j.state == "running") {
                if (j.pid > 1 && (kill(-j.pid, 0) == 0 || errno == EPERM)) watch_adopted(j.id, j.pid);
                else { j.state = "lost"; j.ended = unix_now(); save_job_meta(j); }
            }
            jobs[j.id] = j;
        } catch (...) {}
    }
}

static std::string job_start(const json& args, bool& is_error) {
    if (!args.contains("command") || !args["command"].is_string() || args["command"].get<std::string>().empty()) {
        is_error = true; return "Error: 'command' (string) is required.";
    }
    const std::string command = args["command"].get<std::string>();
    int notify_mode = -1;
    if (args.contains("notify") && args["notify"].is_boolean()) notify_mode = args["notify"].get<bool>() ? 1 : 0;
    std::string cwd = args.value("cwd", "");
    if (!cwd.empty()) {
        std::error_code ec;
        if (!fs::is_directory(cwd, ec)) { is_error = true; return "Error: cwd is not a directory: " + cwd; }
    }
    int id = 0;
    {
        std::lock_guard<std::mutex> lock(jobs_mutex);
        size_t running = 0;
        for (const auto& kv : jobs) if (kv.second.state == "running") ++running;
        if (running >= MAX_RUNNING_JOBS) {
            is_error = true;
            return "Error: too many running jobs. Stop one with stop_job first.";
        }
        id = next_job_id++;
    }
    std::error_code ec;
    fs::create_directories(jobs_dir(), ec);
    chmod(jobs_dir().c_str(), 0700);
    const std::string log_path = job_log_path(id).string();
    const int log_fd = open(log_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (log_fd < 0) { is_error = true; return "Error: could not create log file."; }
    long max_fd = sysconf(_SC_OPEN_MAX);
    if (max_fd < 0 || max_fd > 4096) max_fd = 4096;
    const char* cmd_c = command.c_str();
    const char* cwd_c = cwd.empty() ? nullptr : cwd.c_str();
    const pid_t pid = fork();
    if (pid < 0) { close(log_fd); is_error = true; return "Error: fork failed."; }
    if (pid == 0) {
        setsid();
        std::signal(SIGPIPE, SIG_DFL);
        const int null_fd = open("/dev/null", O_RDONLY);
        if (null_fd >= 0) dup2(null_fd, STDIN_FILENO);
        dup2(log_fd, STDOUT_FILENO);
        dup2(log_fd, STDERR_FILENO);
        for (int fd = 3; fd < max_fd; ++fd) close(fd);
        if (cwd_c && chdir(cwd_c) != 0) _exit(126);
        execlp("sh", "sh", "-c", cmd_c, static_cast<char*>(nullptr));
        _exit(127);
    }
    close(log_fd);
    Job j;
    j.id = id; j.command = command; j.cwd = cwd; j.pid = pid; j.started = unix_now();
    { std::lock_guard<std::mutex> lock(jobs_mutex); jobs[id] = j; save_job_meta(j); }
    watch_child(id, pid, notify_mode);
    return "Started job " + std::to_string(id) + " (pid " + std::to_string(pid) + "). No time limit.\n"
           "Check it with job_status {\"id\": " + std::to_string(id) + "}; stop it with stop_job.\n"
           "Output goes to " + log_path;
}

static std::string tail_lines_of(const fs::path& p, int n, uintmax_t& total_size) {
    std::error_code ec;
    total_size = fs::exists(p, ec) ? fs::file_size(p, ec) : 0;
    if (ec || total_size == 0) { total_size = 0; return ""; }
    const uintmax_t window = 65536;
    const uintmax_t start = total_size > window ? total_size - window : 0;
    std::ifstream in(p, std::ios::binary);
    in.seekg(static_cast<std::streamoff>(start));
    std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (start > 0) {
        const size_t nl = data.find('\n');
        data = (nl == std::string::npos) ? data : data.substr(nl + 1);
    }
    while (!data.empty() && data.back() == '\n') data.pop_back();
    size_t pos = data.size(); int lines = 0;
    while (pos > 0 && lines < n) {
        const size_t prev = data.rfind('\n', pos - 1);
        if (prev == std::string::npos) { pos = 0; ++lines; break; }
        pos = prev; ++lines;
        if (lines >= n) { ++pos; break; }
    }
    return data.substr(pos == 0 || pos > data.size() ? 0 : pos);
}

static std::string job_describe(const Job& j) {
    const long long end = (j.state == "running") ? unix_now() : (j.ended ? j.ended : unix_now());
    std::string s = "Job " + std::to_string(j.id) + " - ";
    if (j.state == "running") s += "RUNNING";
    else if (j.state == "exited") s += "FINISHED (exit code " + std::to_string(j.exit_code) + (j.exit_code == 0 ? ", success)" : ", failed)");
    else if (j.state == "stopped") s += "STOPPED by stop_job (signal " + std::to_string(j.term_signal) + ")";
    else if (j.state == "signaled") s += "KILLED by signal " + std::to_string(j.term_signal) + " (not by stop_job)";
    else s += "ENDED, exit code unknown (Dibs restarted while it ran)";
    s += "\nCommand: " + j.command;
    if (!j.cwd.empty()) s += "\nCwd: " + j.cwd;
    s += "\nStarted: " + format_time(j.started) + " | Elapsed: " + format_duration(end - j.started);
    if (j.state == "running") s += " | PID: " + std::to_string(j.pid);
    return s;
}

static std::string job_status(const json& args, bool& is_error) {
    int id = 0;
    if (!get_job_id(args, id)) { is_error = true; return "Error: 'id' is required."; }
    long long wait_s = std::min<long long>(std::max<long long>(get_int_arg(args, "wait_seconds", 0), 0), 30);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(wait_s);
    Job j;
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(jobs_mutex);
            auto it = jobs.find(id);
            if (it == jobs.end()) { is_error = true; return "Error: no job with id " + std::to_string(id) + "."; }
            j = it->second;
        }
        if (j.state != "running" || std::chrono::steady_clock::now() >= deadline) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    std::string out = job_describe(j);
    uintmax_t size = 0;
    if (args.contains("offset")) {
        const uintmax_t offset = static_cast<uintmax_t>(std::max<long long>(get_int_arg(args, "offset", 0), 0));
        std::error_code ec;
        size = fs::exists(job_log_path(id), ec) ? fs::file_size(job_log_path(id), ec) : 0;
        std::string chunk;
        if (offset < size) {
            const size_t want = static_cast<size_t>(std::min<uintmax_t>(size - offset, 30000));
            std::ifstream in(job_log_path(id), std::ios::binary);
            in.seekg(static_cast<std::streamoff>(offset));
            chunk.resize(want);
            in.read(&chunk[0], static_cast<std::streamsize>(want));
            chunk.resize(static_cast<size_t>(in.gcount()));
        }
        out += "\nOutput: " + std::to_string(size) + " bytes total | next_offset=" + std::to_string(offset + chunk.size());
        out += "\n--- output from byte " + std::to_string(offset) + " ---\n" + chunk;
    } else {
        const int n = static_cast<int>(std::min<long long>(std::max<long long>(get_int_arg(args, "tail_lines", 30), 1), 500));
        std::string tail = tail_lines_of(job_log_path(id), n, size);
        if (tail.size() > 30000) tail = "...\n" + tail.substr(tail.size() - 30000);
        out += "\nOutput: " + std::to_string(size) + " bytes total | next_offset=" + std::to_string(size);
        out += "\n--- last " + std::to_string(n) + " lines ---\n" + (tail.empty() ? "(no output yet)" : tail);
    }
    return out;
}

static std::string job_stop(const json& args, bool& is_error) {
    int id = 0;
    if (!get_job_id(args, id)) { is_error = true; return "Error: 'id' is required."; }
    const bool force = args.value("force", false);
    std::lock_guard<std::mutex> lock(jobs_mutex);
    auto it = jobs.find(id);
    if (it == jobs.end()) { is_error = true; return "Error: no job with id " + std::to_string(id) + "."; }
    Job& j = it->second;
    if (j.state != "running") return "Job " + std::to_string(id) + " is not running.";
    j.stop_requested = true;
    save_job_meta(j);
    const int sig = force ? SIGKILL : SIGTERM;
    kill(-j.pid, sig);
    kill(j.pid, sig);
    if (!force) {
        const pid_t pid = j.pid;
        std::thread([id, pid]() {
            std::this_thread::sleep_for(std::chrono::seconds(5));
            std::lock_guard<std::mutex> lk(jobs_mutex);
            auto f = jobs.find(id);
            if (f != jobs.end() && f->second.state == "running" && f->second.pid == pid) {
                kill(-pid, SIGKILL); kill(pid, SIGKILL);
            }
        }).detach();
    }
    return "Stop requested for job " + std::to_string(id) + ".";
}

static std::string job_list() {
    std::lock_guard<std::mutex> lock(jobs_mutex);
    if (jobs.empty()) return "No jobs.";
    std::string out; int shown = 0;
    for (auto it = jobs.rbegin(); it != jobs.rend() && shown < 30; ++it, ++shown) {
        const Job& j = it->second;
        const long long end = (j.state == "running") ? unix_now() : (j.ended ? j.ended : unix_now());
        std::string st = j.state == "exited" ? "exited(" + std::to_string(j.exit_code) + ")" : j.state;
        std::string cmd = j.command.substr(0, 70);
        std::replace(cmd.begin(), cmd.end(), '\n', ' ');
        out += "#" + std::to_string(j.id) + "  " + st + "  " + format_duration(end - j.started) + "  " + cmd +
               (j.command.size() > 70 ? "..." : "") + "\n";
    }
    return out;
}

// ============================================================================
// MCP helpers
// ============================================================================

static std::string utf8_clean(const std::string& s) {
    std::string out; out.reserve(s.size());
    size_t i = 0; const size_t n = s.size();
    while (i < n) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        size_t len = 0;
        if (c < 0x80) len = 1;
        else if (c >= 0xC2 && c <= 0xDF) len = 2;
        else if (c >= 0xE0 && c <= 0xEF) len = 3;
        else if (c >= 0xF0 && c <= 0xF4) len = 4;
        bool ok = len > 0 && i + len <= n;
        for (size_t k = 1; ok && k < len; ++k)
            if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) ok = false;
        if (ok && len == 3) {
            const unsigned char c1 = static_cast<unsigned char>(s[i + 1]);
            if ((c == 0xE0 && c1 < 0xA0) || (c == 0xED && c1 >= 0xA0)) ok = false;
        }
        if (ok && len == 4) {
            const unsigned char c1 = static_cast<unsigned char>(s[i + 1]);
            if ((c == 0xF0 && c1 < 0x90) || (c == 0xF4 && c1 >= 0x90)) ok = false;
        }
        if (ok) { out.append(s, i, len); i += len; }
        else { out += "\xEF\xBF\xBD"; ++i; }
    }
    return out;
}

static json text_content(const std::string& text) {
    return json::array({json{{"type", "text"}, {"text", utf8_clean(text)}}});
}

static bool parse_extension_mcp_result(const std::string& raw, json& content, bool& is_error) {
    try {
        const json parsed = json::parse(raw);
        if (!parsed.is_object() || !parsed.contains("_dibs_mcp_content") || !parsed["_dibs_mcp_content"].is_array())
            return false;
        json validated = json::array();
        for (const auto& item : parsed["_dibs_mcp_content"]) {
            if (!item.is_object() || !item.contains("type") || !item["type"].is_string()) continue;
            const std::string type = item["type"].get<std::string>();
            if (type == "text" && item.contains("text") && item["text"].is_string()) {
                validated.push_back({{"type", "text"}, {"text", item["text"]}});
            } else if (type == "image" && item.contains("data") && item["data"].is_string() &&
                       item.contains("mimeType") && item["mimeType"].is_string()) {
                if (item["mimeType"].get<std::string>().rfind("image/", 0) == 0)
                    validated.push_back({{"type", "image"}, {"data", item["data"]}, {"mimeType", item["mimeType"]}});
            }
        }
        if (validated.empty()) return false;
        content = std::move(validated);
        is_error = parsed.value("_dibs_is_error", false);
        return true;
    } catch (...) { return false; }
}

// ============================================================================
// Tool switches and client tracking (used by the terminal panel)
// ============================================================================

static std::mutex disabled_mutex;
static std::set<std::string> disabled_tools;

static fs::path disabled_file() { return dibs_home() / "disabled_tools.json"; }

static bool tool_disabled(const std::string& name) {
    std::lock_guard<std::mutex> lock(disabled_mutex);
    return disabled_tools.count(name) > 0;
}

// Call with disabled_mutex held.
static void save_disabled_tools() {
    json arr = json::array();
    for (const auto& n : disabled_tools) arr.push_back(n);
    write_private_file(disabled_file(), arr.dump() + "\n");
}

static void load_disabled_tools() {
    std::ifstream in(disabled_file());
    if (!in) return;
    try {
        const json arr = json::parse(in);
        std::lock_guard<std::mutex> lock(disabled_mutex);
        if (arr.is_array()) for (const auto& v : arr) if (v.is_string()) disabled_tools.insert(v.get<std::string>());
    } catch (...) {}
}

// MCP over HTTP has no permanent connection, so a "connected AI" is a client that talked to Dibs recently.
struct ClientInfo { std::string name, ip, agent; long long first = 0, last = 0, calls = 0; };
static std::mutex clients_mutex;
static std::map<std::string, ClientInfo> clients;

static void note_client(const httplib::Request& req, const json& request) {
    try {
        std::string ip = req.get_header_value("CF-Connecting-IP");
        if (ip.empty()) ip = req.get_header_value("X-Forwarded-For");
        if (ip.empty()) ip = req.remote_addr;
        const std::string agent = truncate_utf8(req.get_header_value("User-Agent"), 60);
        const std::string key = ip + "|" + agent;
        const long long now = unix_now();
        std::lock_guard<std::mutex> lock(clients_mutex);
        for (auto it = clients.begin(); it != clients.end();) {
            if (now - it->second.last > 3600) it = clients.erase(it); else ++it;
        }
        if (clients.size() >= 64 && !clients.count(key)) return;
        ClientInfo& c = clients[key];
        if (c.first == 0) { c.first = now; c.ip = ip; c.agent = agent; }
        c.last = now;
        if (!request.is_object() || !request.contains("method") || !request["method"].is_string()) return;
        const std::string method = request["method"].get<std::string>();
        if (method == "tools/call") ++c.calls;
        if (method == "initialize" && request.contains("params") && request["params"].is_object()) {
            const json& ci = request["params"].contains("clientInfo") ? request["params"]["clientInfo"] : json();
            if (ci.is_object() && ci.contains("name") && ci["name"].is_string())
                c.name = truncate_utf8(ci["name"].get<std::string>(), 40);
        }
    } catch (...) {}
}

static json tool_definition(const std::string& name, const std::string& description) {
    return {
        {"name", name},
        {"description", description},
        {"inputSchema", {{"type", "object"}, {"properties", json::object()}, {"additionalProperties", true}}}
    };
}

// ============================================================================
// Automatic safety guard (no setup needed)
//   Refuses a few catastrophic shell commands (rm -rf /, mkfs, ...)
//   Set DIBS_ALLOW_DANGEROUS=1 to turn the guard off.
// ============================================================================

static bool is_protected_path(std::string arg) {
    arg.erase(std::remove_if(arg.begin(), arg.end(), [](char c) { return c == '"' || c == '\''; }), arg.end());
    if (arg.size() >= 2 && arg.compare(arg.size() - 2, 2, "/*") == 0) arg.resize(arg.size() - 2);
    while (!arg.empty() && arg.back() == '/') arg.pop_back();
    if (arg.empty()) return true;  // "/" or "/*"
    static const char* const protected_paths[] = {
        "~", "$home", "${home}", "/etc", "/usr", "/bin", "/sbin", "/lib", "/boot", "/dev", "/proc",
        "/sys", "/var", "/system", "/data", "/sdcard", "/storage", "/home", "/root"};
    for (const char* p : protected_paths) if (arg == p) return true;
    return false;
}

static bool is_destructive_command(const std::string& cmd) {
    const char* allow = std::getenv("DIBS_ALLOW_DANGEROUS");
    if (allow && std::string(allow) == "1") return false;

    std::string c = cmd;
    std::transform(c.begin(), c.end(), c.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });

    std::string squeezed;
    for (char ch : c) if (!std::isspace(static_cast<unsigned char>(ch))) squeezed += ch;
    if (squeezed.find(":(){:|:&};:") != std::string::npos) return true;  // fork bomb
    static const char* const raw_devices[] = {">/dev/sd", ">/dev/nvme", ">/dev/mmcblk", ">/dev/vd"};
    for (const char* d : raw_devices) if (squeezed.find(d) != std::string::npos) return true;

    for (char& ch : c) if (ch == ';' || ch == '|' || ch == '&' || ch == '(' || ch == ')' || ch == '`' || ch == '\n') ch = '\x01';
    std::vector<std::string> segments;
    {
        size_t from = 0;
        while (from <= c.size()) {
            size_t to = c.find('\x01', from);
            if (to == std::string::npos) to = c.size();
            segments.push_back(c.substr(from, to - from));
            from = to + 1;
        }
    }
    for (const auto& seg : segments) {
        std::vector<std::string> tok;
        std::string cur;
        for (char ch : seg) {
            if (std::isspace(static_cast<unsigned char>(ch))) { if (!cur.empty()) { tok.push_back(cur); cur.clear(); } }
            else cur += ch;
        }
        if (!cur.empty()) tok.push_back(cur);
        size_t i = 0;
        while (i < tok.size() && (tok[i] == "sudo" || tok[i] == "env" || tok[i] == "command" || tok[i] == "nohup" || tok[i] == "time")) ++i;
        if (i >= tok.size()) continue;
        std::string prog = tok[i];
        const size_t slash = prog.find_last_of('/');
        if (slash != std::string::npos) prog = prog.substr(slash + 1);
        const auto flag_has = [&](char f) {
            for (size_t k = i + 1; k < tok.size(); ++k)
                if (tok[k].size() > 1 && tok[k][0] == '-' && tok[k][1] != '-' && tok[k].find(f) != std::string::npos) return true;
            return false;
        };
        const auto has_tok = [&](const char* t) {
            for (size_t k = i + 1; k < tok.size(); ++k) if (tok[k] == t) return true;
            return false;
        };

        if (prog == "rm") {
            const bool recursive = flag_has('r') || has_tok("--recursive") || has_tok("--no-preserve-root");
            if (!recursive) continue;
            if (has_tok("--no-preserve-root")) return true;
            for (size_t k = i + 1; k < tok.size(); ++k)
                if (tok[k][0] != '-' && is_protected_path(tok[k])) return true;
        } else if (prog.rfind("mkfs", 0) == 0) {
            return true;
        } else if (prog == "dd") {
            for (size_t k = i + 1; k < tok.size(); ++k) if (tok[k].rfind("of=/dev/", 0) == 0) return true;
        } else if (prog == "chmod" || prog == "chown" || prog == "chgrp") {
            if (!(flag_has('r') || has_tok("--recursive"))) continue;
            for (size_t k = i + 1; k < tok.size(); ++k)
                if (tok[k][0] != '-' && is_protected_path(tok[k])) return true;
        }
    }
    return false;
}

// ============================================================================
// Goal mode ("dibs-claw"): keeps the AI that is already connected working.
// No external AI and no API key: when a tool call carries a "goal", the result
// ends with a short reminder telling the AI to keep going (or to stop and
// summarize once max_steps is reached). The AI decides; Dibs only nudges.
// ============================================================================

struct GoalState { int step = 0; std::chrono::steady_clock::time_point last; };
static std::mutex goal_mutex;
static std::map<std::string, GoalState> goal_states;

static std::string goal_footer(const std::string& goal, int max_steps, bool is_error) {
    int step = 0;
    {
        std::lock_guard<std::mutex> lock(goal_mutex);
        const auto now = std::chrono::steady_clock::now();
        for (auto it = goal_states.begin(); it != goal_states.end();) {
            if (now - it->second.last > std::chrono::hours(1)) it = goal_states.erase(it); else ++it;
        }
        if (goal_states.size() >= 64 && !goal_states.count(goal)) goal_states.erase(goal_states.begin());
        GoalState& st = goal_states[goal];
        st.step += 1;
        st.last = now;
        step = st.step;
        if (step >= max_steps) goal_states.erase(goal);
    }
    const std::string label = "[dibs] Goal mode, step " + std::to_string(std::min(step, max_steps)) + "/" + std::to_string(max_steps);
    if (step >= max_steps)
        return "\n\n" + label + ": step limit reached. Do not call more tools. Tell the user what is done and what is left.";
    return "\n\n" + label + ". Goal: " + goal + "\n" +
           (is_error ? "This step failed: fix it or try another way. " : "") +
           "If the goal is not finished yet, continue now: call the next tool (pass the same \"goal\" again) "
           "without asking the user. When it is finished, stop and give the user a short summary.";
}

static json process_mcp_request(const json& req) {
    if (!req.is_object() || !req.contains("method") || !req["method"].is_string()) {
        return {{"jsonrpc", "2.0"}, {"id", req.value("id", json(nullptr))}, {"error", {{"code", -32600}, {"message", "Invalid Request"}}}};
    }
    const bool has_id = req.contains("id");
    const json id = has_id ? req["id"] : json(nullptr);
    const std::string method = req["method"].get<std::string>();
    if (!has_id) return json();
    json response = {{"jsonrpc", "2.0"}, {"id", id}};

    if (method == "initialize") {
        static const char* const supported[] = {"2025-06-18", "2025-03-26", "2024-11-05"};
        std::string version = supported[0];
        if (req.contains("params") && req["params"].is_object() &&
            req["params"].contains("protocolVersion") && req["params"]["protocolVersion"].is_string()) {
            const std::string wanted = req["params"]["protocolVersion"].get<std::string>();
            for (const char* v : supported) if (wanted == v) { version = wanted; break; }
        }
        response["result"] = {
            {"protocolVersion", version},
            {"capabilities", {{"tools", json::object()}}},
            {"serverInfo", {{"name", "dibs-mega"}, {"version", DIBS_VERSION}}}
        };
        return response;
    }
    if (method == "ping") { response["result"] = json::object(); return response; }

    if (method == "tools/list") {
        json tools = json::array({
            {{"name", "run_command"}, {"description", "Execute a shell command with a 60s timeout. Very long output is shortened (start and end are kept)."}, {"inputSchema", {{"type", "object"}, {"properties", {{"command", {{"type", "string"}}}}}, {"required", json::array({"command"})}}}},
            {{"name", "read_file"}, {"description", "Read a file. Optional start_line/end_line (1-based) read only that range. Long output is cut at max_chars (default 50000) and says how to continue."}, {"inputSchema", {{"type", "object"}, {"properties", {{"path", {{"type", "string"}}}, {"start_line", {{"type", "integer"}}}, {"end_line", {{"type", "integer"}}}, {"max_chars", {{"type", "integer"}}}}}, {"required", json::array({"path"})}}}},
            {{"name", "write_file"}, {"description", "Write to a file."}, {"inputSchema", {{"type", "object"}, {"properties", {{"path", {{"type", "string"}}}, {"content", {{"type", "string"}}}}}, {"required", json::array({"path", "content"})}}}},
            {{"name", "list_dir"}, {"description", "List files in a directory."}, {"inputSchema", {{"type", "object"}, {"properties", {{"path", {{"type", "string"}}}}}, {"required", json::array({"path"})}}}},
            {{"name", "fetch_url"}, {"description", "Fetch URL content over HTTP/HTTPS."}, {"inputSchema", {{"type", "object"}, {"properties", {{"url", {{"type", "string"}}}}}, {"required", json::array({"url"})}}}},
            {{"name", "get_battery"}, {"description", "Get battery percentage."}, {"inputSchema", {{"type", "object"}, {"properties", json::object()}}}},
            {{"name", "sys_info"}, {"description", "Get system information."}, {"inputSchema", {{"type", "object"}, {"properties", json::object()}}}},
            {{"name", "search_code"}, {"description", "Search for a text pattern recursively using grep."}, {"inputSchema", {{"type", "object"}, {"properties", {{"path", {{"type", "string"}}}, {"pattern", {{"type", "string"}}}}}, {"required", json::array({"path", "pattern"})}}}},
            {{"name", "debug_binary"}, {"description", "Run a binary with gdb."}, {"inputSchema", {{"type", "object"}, {"properties", {{"binary_path", {{"type", "string"}}}, {"args", {{"type", "string"}}}}}, {"required", json::array({"binary_path"})}}}},
            {{"name", "get_thermal"}, {"description", "Get battery temperature in Celsius (via Termux:API)."}, {"inputSchema", {{"type", "object"}, {"properties", json::object()}}}}
        });
        tools.push_back({{"name", "start_job"}, {"description", "Run a shell command in the background with NO time limit. Sends a phone notification when it ends (automatic for jobs that ran 30s+; set notify true/false to force)."},
            {"inputSchema", {{"type", "object"}, {"properties", {{"command", {{"type", "string"}}}, {"cwd", {{"type", "string"}}}, {"notify", {{"type", "boolean"}}}}}, {"required", json::array({"command"})}}}});
        tools.push_back({{"name", "job_status"}, {"description", "Check a background job."},
            {"inputSchema", {{"type", "object"}, {"properties", {{"id", {{"type", "integer"}}}, {"tail_lines", {{"type", "integer"}}}, {"offset", {{"type", "integer"}}}, {"wait_seconds", {{"type", "integer"}}}}}, {"required", json::array({"id"})}}}});
        tools.push_back({{"name", "stop_job"}, {"description", "Stop a background job."},
            {"inputSchema", {{"type", "object"}, {"properties", {{"id", {{"type", "integer"}}}, {"force", {{"type", "boolean"}}}}}, {"required", json::array({"id"})}}}});
        tools.push_back({{"name", "list_jobs"}, {"description", "List background jobs."},
            {"inputSchema", {{"type", "object"}, {"properties", json::object()}}}});

        tools.push_back({{"name", "edit_file"}, {"description", "Edit a file by replacing exact text (old_str -> new_str) without rewriting the whole file. old_str must match exactly once unless replace_all is true."},
            {"inputSchema", {{"type", "object"}, {"properties", {{"path", {{"type", "string"}}}, {"old_str", {{"type", "string"}}}, {"new_str", {{"type", "string"}}}, {"replace_all", {{"type", "boolean"}}}}}, {"required", json::array({"path", "old_str", "new_str"})}}}});
        tools.push_back({{"name", "find_files"}, {"description", "Find files and folders by name pattern (e.g. *.cpp) under a directory. Case-insensitive."},
            {"inputSchema", {{"type", "object"}, {"properties", {{"pattern", {{"type", "string"}}}, {"path", {{"type", "string"}}}, {"max_depth", {{"type", "integer"}}}, {"max_results", {{"type", "integer"}}}}}, {"required", json::array({"pattern"})}}}});
        tools.push_back({{"name", "notify"}, {"description", "Show a notification on the phone (Termux:API)."},
            {"inputSchema", {{"type", "object"}, {"properties", {{"message", {{"type", "string"}}}, {"title", {{"type", "string"}}}}}, {"required", json::array({"message"})}}}});

        for (const auto& ext : extensions_snapshot()) tools.push_back(tool_definition(ext.name, ext.description));

        // Every tool takes these 2 params (goal mode, see goal_footer above): "goal" is required, "max_steps" is optional.
        static const json goal_params = {
            {"goal", {{"type", "string"}, {"description", "Required. The goal of the current task in one short sentence. Pass the same goal on every call of the task; the result ends with a reminder to keep going toward it."}}},
            {"max_steps", {{"type", "integer"}, {"description", "Optional. Step cap for goal mode (default 20, max 50)."}}}
        };
        for (auto& t : tools) {
            for (auto it = goal_params.begin(); it != goal_params.end(); ++it)
                t["inputSchema"]["properties"][it.key()] = it.value();
            if (!t["inputSchema"].contains("required") || !t["inputSchema"]["required"].is_array())
                t["inputSchema"]["required"] = json::array();
            t["inputSchema"]["required"].push_back("goal");
        }

        {
            json visible = json::array();
            for (auto& t : tools) if (!tool_disabled(t.value("name", std::string()))) visible.push_back(t);
            tools = std::move(visible);
        }

        response["result"] = {{"tools", tools}};
        return response;
    }

    if (method == "tools/call") {
        try {
            if (!req.contains("params") || !req["params"].is_object() || !req["params"].contains("name"))
                return {{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", -32602}, {"message", "Invalid params"}}}};
            const auto& params = req["params"];
            const std::string tool_name = params["name"].get<std::string>();
            json call_args = params.value("arguments", json::object());

            // Goal mode: take "goal" / "max_steps" out so tools never see them.
            std::string goal; int goal_max_steps = 20;
            if (call_args.is_object()) {
                if (call_args.contains("goal") && call_args["goal"].is_string()) goal = call_args["goal"].get<std::string>();
                goal_max_steps = static_cast<int>(std::min<long long>(std::max<long long>(get_int_arg(call_args, "max_steps", 20), 1), 50));
                call_args.erase("goal"); call_args.erase("max_steps");
            }
            const json args = call_args;

            std::string result_text; json content; bool is_error = false; bool extension_found = false;

            const bool blocked = (tool_name == "run_command" || tool_name == "start_job") &&
                                 args.contains("command") && args["command"].is_string() &&
                                 is_destructive_command(args["command"].get<std::string>());

            if (tool_disabled(tool_name)) {
                result_text = "Tool '" + tool_name + "' is turned off in the Dibs terminal panel (type: enable " + tool_name + ").";
                is_error = true;
            }
            else if (blocked) {
                result_text = "Blocked by Dibs safety guard: this command looks destructive (it could wipe the system or a disk). "
                              "Use a more specific path if this was intentional.";
                is_error = true;
            }
            else if (tool_name == "run_command") result_text = exec_command(args["command"]);
            else if (tool_name == "start_job") result_text = job_start(args, is_error);
            else if (tool_name == "job_status") result_text = job_status(args, is_error);
            else if (tool_name == "stop_job") result_text = job_stop(args, is_error);
            else if (tool_name == "list_jobs") result_text = job_list();
            else if (tool_name == "read_file") {
                const long long max_chars = std::max<long long>(1000, std::min<long long>(get_int_arg(args, "max_chars", 50000), 500000));
                result_text = read_file_range(args["path"].get<std::string>(), get_int_arg(args, "start_line", 0),
                                              get_int_arg(args, "end_line", 0), static_cast<size_t>(max_chars));
                if (result_text.rfind("Error:", 0) == 0) is_error = true;
            }
            else if (tool_name == "edit_file") result_text = edit_file(args, is_error);
            else if (tool_name == "find_files") {
                result_text = find_files(args.value("path", std::string(".")), args.value("pattern", std::string("*")),
                                         get_int_arg(args, "max_depth", 10), get_int_arg(args, "max_results", 200));
                if (result_text.rfind("Error:", 0) == 0) is_error = true;
            }
            else if (tool_name == "notify") {
                const std::string message = args.value("message", std::string());
                std::string err;
                if (message.empty()) { result_text = "Error: 'message' is required."; is_error = true; }
                else if (send_notification(args.value("title", std::string("Dibs")), message, err)) result_text = "Notification sent.";
                else { result_text = "Error: " + err; is_error = true; }
            }
            else if (tool_name == "write_file") result_text = write_file(args["path"], args["content"]);
            else if (tool_name == "list_dir") result_text = list_dir(args["path"]);
            else if (tool_name == "fetch_url") result_text = fetch_url(args["url"]);
            else if (tool_name == "get_battery") {
                result_text = read_file("/sys/class/power_supply/battery/capacity");
                if (result_text.rfind("Error:", 0) == 0) is_error = true;
                else result_text = "Battery: " + result_text + "%";
            }
            else if (tool_name == "sys_info") result_text = exec_command("uname -a && df -h /data && free -h");
            else if (tool_name == "search_code") result_text = exec_command("grep -rn " + shell_quote(args["pattern"].get<std::string>()) + " " + shell_quote(args["path"].get<std::string>()));
            else if (tool_name == "debug_binary") result_text = debug_binary(args["binary_path"].get<std::string>(), args.value("args", std::string()));
            else if (tool_name == "get_thermal") {
                // Termux:API only reports the battery temperature, not the CPU temperature.
                const std::string raw = exec_command("timeout 15s termux-battery-status");
                const json status = json::parse(raw, nullptr, false);
                if (status.is_object() && status.contains("temperature") && status["temperature"].is_number()) {
                    char text[64];
                    std::snprintf(text, sizeof(text), "Battery Temperature: %.1f °C", status["temperature"].get<double>());
                    result_text = text;
                } else {
                    result_text = "Error: termux-battery-status failed. Install the Termux:API app and run: pkg install termux-api\n" + utf8_clean(raw.substr(0, 300));
                    is_error = true;
                }
            } else {
                const auto exts = extensions_snapshot();
                for (const auto& ext : exts) {
                    if (tool_name == ext.name) {
                        extension_found = true;
                        const char* ext_result = ext.exec(args.dump().c_str());
                        if (!ext_result) { result_text = "Extension returned null."; is_error = true; }
                        else {
                            result_text = ext_result;
                            if (!parse_extension_mcp_result(result_text, content, is_error)) content = text_content(result_text);
                        }
                        break;
                    }
                }
                if (!extension_found) return {{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", -32601}, {"message", "Tool not found: " + tool_name}}}};
            }
            if (content.is_null()) content = text_content(result_text);
            if (!goal.empty() && content.is_array())
                content.push_back({{"type", "text"}, {"text", utf8_clean(goal_footer(goal, goal_max_steps, is_error))}});
            else if (goal.empty() && content.is_array())
                content.push_back({{"type", "text"}, {"text", "\n\n[dibs] The \"goal\" parameter is required. Pass the goal of the task on your next call."}});
            response["result"] = {{"content", content}};
            if (is_error) response["result"]["isError"] = true;
            return response;
        } catch (const std::exception& e) {
            return {{"jsonrpc", "2.0"}, {"id", id}, {"result", {{"content", text_content(std::string("Error: ") + e.what())}, {"isError", true}}}};
        }
    }
    return {{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", -32601}, {"message", "Method not found"}}}};
}

// ============================================================================
// Settings & security helpers
// ============================================================================

struct Settings {
    std::string token;
    std::string tunnel_token;
    std::string public_host;
    std::string ngrok_domain;
};

static std::string trim(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    size_t i = 0;
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    return s.substr(i);
}

static std::string to_lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
    return s;
}

static bool ends_with(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

static std::string normalize_host(std::string h) {
    h = trim(h);
    if (h.rfind("https://", 0) == 0) h = h.substr(8);
    else if (h.rfind("http://", 0) == 0) h = h.substr(7);
    const size_t slash = h.find('/');
    if (slash != std::string::npos) h = h.substr(0, slash);
    return to_lower(h);
}

static fs::path dibs_home() {
    const char* custom = std::getenv("DIBS_HOME");
    if (custom && *custom) return fs::path(custom);
    const char* home = std::getenv("HOME");
    return fs::path((home && *home) ? home : ".") / ".dibs";
}

static bool is_loopback(const std::string& host) {
    return host == "127.0.0.1" || host == "localhost" || host == "::1";
}

static bool write_private_file(const fs::path& p, const std::string& data) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    if (ec) return false;
    struct stat parent_st{};
    if (::lstat(p.parent_path().c_str(), &parent_st) != 0 ||
        !S_ISDIR(parent_st.st_mode) || S_ISLNK(parent_st.st_mode)) return false;
    if (::chmod(p.parent_path().c_str(), 0700) != 0) return false;
    int flags = O_WRONLY | O_CREAT | O_TRUNC;
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int fd = open(p.c_str(), flags, 0600);
    if (fd < 0) return false;
    struct stat file_st{};
    if (fstat(fd, &file_st) != 0 || !S_ISREG(file_st.st_mode)) { close(fd); return false; }
    fchmod(fd, 0600);
    size_t off = 0;
    while (off < data.size()) {
        const ssize_t n = ::write(fd, data.data() + off, data.size() - off);
        if (n <= 0) { close(fd); return false; }
        off += static_cast<size_t>(n);
    }
    close(fd);
    return true;
}

static std::string generate_token() {
    unsigned char buf[32];
    bool ok = false;
    if (FILE* f = std::fopen("/dev/urandom", "rb")) {
        ok = std::fread(buf, 1, sizeof(buf), f) == sizeof(buf);
        std::fclose(f);
    }
    if (!ok) {
        std::random_device rd;
        for (auto& b : buf) b = static_cast<unsigned char>(rd() & 0xff);
    }
    static const char* hex = "0123456789abcdef";
    std::string t;
    for (unsigned char b : buf) { t += hex[b >> 4]; t += hex[b & 15]; }
    return t;
}

static std::string load_or_create_token(bool rotate) {
    const fs::path p = dibs_home() / "token";
    if (!rotate) {
        struct stat token_st{};
        const bool safe_token_file = ::lstat(p.c_str(), &token_st) == 0 &&
                                     S_ISREG(token_st.st_mode) &&
                                     token_st.st_uid == geteuid() &&
                                     (token_st.st_mode & 0077) == 0;
        if (safe_token_file) {
            std::ifstream in(p);
            std::string t;
            if (in && std::getline(in, t)) {
                t = trim(t);
                if (t.size() >= 32) return t;
            }
        }
    }
    const std::string t = generate_token();
    if (!write_private_file(p, t + "\n"))
        std::cerr << "[Dibs] WARNING: could not save the token.\n";
    return t;
}

static void load_settings_file(Settings& s) {
    const fs::path config_path = dibs_home() / "config.json";
    struct stat config_st{};
    if (::lstat(config_path.c_str(), &config_st) != 0 || !S_ISREG(config_st.st_mode) ||
        config_st.st_uid != geteuid() || (config_st.st_mode & 0077) != 0) return;
    std::ifstream in(config_path);
    if (!in) return;
    try {
        const json j = json::parse(in);
        s.tunnel_token = j.value("tunnel_token", s.tunnel_token);
        s.public_host = j.value("public_host", s.public_host);
        s.ngrok_domain = j.value("ngrok_domain", s.ngrok_domain);
    } catch (...) {}
}

static void save_settings_file(const Settings& s) {
    const json j = {{"tunnel_token", s.tunnel_token}, {"public_host", s.public_host}, {"ngrok_domain", s.ngrok_domain}};
    if (!write_private_file(dibs_home() / "config.json", j.dump(2) + "\n"))
        std::cerr << "[Dibs] WARNING: could not save settings.\n";
}

static bool safe_equals(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i) diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    return diff == 0;
}

static bool is_authorized_mcp(const httplib::Request& req, const std::string& token) {
    if (token.empty()) return false;
    const std::string auth = req.get_header_value("Authorization");
    if (auth.rfind("Bearer ", 0) == 0 && safe_equals(auth.substr(7), token)) return true;
    const std::string prefix = "/mcp/";
    if (req.path.rfind(prefix, 0) == 0 && safe_equals(req.path.substr(prefix.size()), token)) return true;
    return false;
}

static std::string host_without_port(std::string h) {
    h = trim(h);
    if (!h.empty() && h[0] == '[') {
        const size_t e = h.find(']');
        return to_lower(e == std::string::npos ? h : h.substr(1, e - 1));
    }
    const size_t c = h.rfind(':');
    if (c != std::string::npos && h.find(':') == c) h = h.substr(0, c);
    return to_lower(h);
}

static bool is_ip_literal(const std::string& h) {
    if (h.empty()) return false;
    if (h.find(':') != std::string::npos) return true;
    return std::all_of(h.begin(), h.end(), [](unsigned char c) { return std::isdigit(c) || c == '.'; });
}

static bool host_allowed(const std::string& raw_host, const Settings& s) {
    const std::string h = host_without_port(raw_host);
    if (h.empty()) return false;
    if (h == "localhost" || is_ip_literal(h)) return true;
    if (!s.public_host.empty() && h == s.public_host) return true;
    if (!s.ngrok_domain.empty() && h == s.ngrok_domain) return true;
    if (ends_with(h, ".trycloudflare.com")) return true;
    return false;
}

static std::mutex fail_mutex;
static std::map<std::string, std::deque<std::chrono::steady_clock::time_point>> fail_times;

// Rate-limit each peer separately. A global counter lets one remote host lock
// every legitimate Dibs client out by sending ten bad tokens.
static bool too_many_failures(const std::string& peer) {
    std::lock_guard<std::mutex> lock(fail_mutex);
    const auto now = std::chrono::steady_clock::now();
    auto it = fail_times.find(peer);
    if (it == fail_times.end()) return false;
    auto& times = it->second;
    while (!times.empty() && now - times.front() > std::chrono::seconds(60)) times.pop_front();
    if (times.empty()) { fail_times.erase(it); return false; }
    return times.size() >= 10;
}

static void record_failure(const std::string& peer) {
    std::lock_guard<std::mutex> lock(fail_mutex);
    if (fail_times.size() >= 256 && !fail_times.count(peer)) fail_times.erase(fail_times.begin());
    fail_times[peer].push_back(std::chrono::steady_clock::now());
}

// ============================================================================
// print_help
// ============================================================================

static void print_help() {
    std::cout <<
        "Dibs v" << DIBS_VERSION << " - MCP server\n\n"
        "Usage: dibs [options]\n"
        "  (no options)           Interactive start\n"
        "  --local                Only this device\n"
        "  --remote               Allow devices on your network\n"
        "  --tunnel               Also open a public HTTPS link\n"
        "  --no-tunnel            Do not open a public link\n"
        "  --host <addr>          Bind address (default 127.0.0.1)\n"
        "  --port <n>             Port (default 8080)\n"
        "  --token <secret>       Use your own access secret (min 16 chars)\n"
        "  --reset-token          Generate a new saved secret\n"
        "\n"
        "Fixed public link:\n"
        "  --tunnel-token <tok>   Cloudflare named-tunnel token\n"
        "  --public-host <host>   Hostname of that tunnel\n"
        "  --ngrok-domain <host>  ngrok static domain\n\n"
        "MCP:    http://<host>:<port>/mcp/<token>  (token in URL for the AI)\n\n"
        "Env: DIBS_HOST, DIBS_PORT, DIBS_TOKEN, DIBS_TUNNEL_TOKEN, DIBS_PUBLIC_HOST,\n"
        "     DIBS_NGROK_DOMAIN, DIBS_HOME, DIBS_EXTENSIONS_DIR, DIBS_CXX\n";
}

// ============================================================================
// Interactive prompts
// ============================================================================

static void fix_terminal() {
    if (!isatty(STDIN_FILENO)) return;
    termios t{};
    if (tcgetattr(STDIN_FILENO, &t) != 0) return;
    t.c_iflag |= ICRNL;
    t.c_iflag &= ~(INLCR | IGNCR);
    t.c_oflag |= OPOST | ONLCR;
    t.c_lflag |= ICANON | ECHO | ISIG | IEXTEN;
    tcsetattr(STDIN_FILENO, TCSANOW, &t);
}

static bool ask_yes_no(const std::string& question) {
    std::cout << question << " [y/N]: " << std::flush;
    std::string a;
    if (!std::getline(std::cin, a)) return false;
    a = to_lower(trim(a));
    return a == "y" || a == "yes" || a == "1" || a == "ا" || a == "اه" || a == "أه" || a == "آه" || a == "نعم";
}

// ============================================================================
// Public tunnel
// ============================================================================

static std::mutex out_mutex;
static const char* UI_LINE = "──────────────────────────────────────────────────────";

static void ui_row(const std::string& label, const std::string& value) {
    std::cout << "  " << std::left << std::setw(12) << label << value << "\n";
}

static std::mutex link_mutex;
static std::string public_link_value;  // last public link printed, for the panel's "link" command

static void print_public_link(const std::string& url, bool fixed) {
    std::lock_guard<std::mutex> lock(out_mutex);
    { std::lock_guard<std::mutex> l(link_mutex); public_link_value = url; }
    std::cout << "\n  ● Public link " << (fixed ? "(fixed, never changes)" : "(changes every run)") << "\n"
              << "    " << url << "\n";
    if (!fixed) std::cout << "    Tip: for a fixed link use --ngrok-domain <domain> (see --help)\n";
    std::cout << "    Keep it private - it gives full control of this device.\n\n" << std::flush;
}

static std::atomic<pid_t> tunnel_pid{-1};
static std::atomic<bool> tunnel_stopping{false};

static void stop_tunnel() {
    tunnel_stopping = true;
    const pid_t pid = tunnel_pid.load();
    if (pid > 0) {
        kill(-pid, SIGTERM);
        kill(pid, SIGTERM);
        waitpid(pid, nullptr, 0);
        tunnel_pid = -1;
    }
}

static void on_signal(int) {
    tunnel_stopping = true;
    const pid_t pid = tunnel_pid.load();
    if (pid > 0) { kill(-pid, SIGTERM); kill(pid, SIGTERM); }
    _exit(0);
}

struct TunnelSpec {
    std::vector<std::string> args;
    std::string env_token;  // exported as TUNNEL_TOKEN for the tunnel process only (named tunnel)
    bool quick = false;
    std::string mcp_token;
};

static pid_t spawn_tunnel(const TunnelSpec& spec, int& read_fd) {
    int fds[2];
    if (pipe(fds) != 0) return -1;
    fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    std::vector<char*> argv;
    for (const auto& a : spec.args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    const pid_t pid = fork();
    if (pid < 0) { close(fds[0]); close(fds[1]); return -1; }
    if (pid == 0) {
        setsid();
        const int null_fd = open("/dev/null", O_RDONLY);
        if (null_fd >= 0) { dup2(null_fd, STDIN_FILENO); if (null_fd != STDIN_FILENO) close(null_fd); }
        dup2(fds[1], STDOUT_FILENO);
        dup2(fds[1], STDERR_FILENO);
        close(fds[0]); close(fds[1]);
        if (!spec.env_token.empty()) setenv("TUNNEL_TOKEN", spec.env_token.c_str(), 1);
        execvp(argv[0], argv.data());
        _exit(127);
    }
    close(fds[1]);
    read_fd = fds[0];
    return pid;
}

// Reads the tunnel's output; if the tunnel process dies, starts it again (waiting 3s, then longer, up to 60s).
static void tunnel_supervisor(TunnelSpec spec, pid_t pid, int fd) {
    int delay = 3;
    for (;;) {
        const auto began = std::chrono::steady_clock::now();
        if (pid > 0) {
            if (FILE* f = fdopen(fd, "r")) {
                const std::regex re(R"(https://[a-z0-9-]+\.trycloudflare\.com)");
                char line[1024];
                bool printed = false;
                while (fgets(line, sizeof(line), f)) {
                    std::cmatch m;
                    if (spec.quick && !printed && std::regex_search(line, m, re)) {
                        print_public_link(m.str() + "/mcp/" + spec.mcp_token, false);
                        printed = true;
                    }
                    if (!spec.quick) {
                        const std::string l(line);
                        if (l.find("ERR_NGROK") != std::string::npos || l.find("lvl=eror") != std::string::npos || l.find(" ERR ") != std::string::npos) {
                            std::lock_guard<std::mutex> lock(out_mutex);
                            std::cout << "  ! tunnel: " << trim(l.substr(0, 300)) << std::endl;
                        }
                    }
                }
                fclose(f);
            } else {
                close(fd);
            }
            int status = 0; pid_t r;
            do { r = waitpid(pid, &status, 0); } while (r < 0 && errno == EINTR);
        }
        if (tunnel_stopping) return;

        const long long ran = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - began).count();
        delay = (ran > 60) ? 3 : std::min(delay * 2, 60);
        {
            std::lock_guard<std::mutex> lock(out_mutex);
            std::cout << "[Dibs] Tunnel stopped. Reconnecting in " << delay << "s..." << std::endl;
        }
        for (int i = 0; i < delay && !tunnel_stopping; ++i) std::this_thread::sleep_for(std::chrono::seconds(1));
        if (tunnel_stopping) return;

        int new_fd = -1;
        pid = spawn_tunnel(spec, new_fd);
        fd = new_fd;
        tunnel_pid = pid;
        if (tunnel_stopping && pid > 0) { kill(-pid, SIGTERM); kill(pid, SIGTERM); return; }
    }
}

static bool start_tunnel(int port, const Settings& s) {
    enum Mode { QUICK, NAMED, NGROK } mode = QUICK;
    std::vector<std::string> args;
    std::string binary;

    if (!s.tunnel_token.empty()) {
        mode = NAMED;
        binary = "cloudflared";
        args = {"cloudflared", "tunnel", "--no-autoupdate", "run"};
    } else if (!s.ngrok_domain.empty()) {
        mode = NGROK;
        binary = "ngrok";
        args = {"ngrok", "http", "--url=https://" + s.ngrok_domain, "--log=stdout", "--log-format=logfmt", std::to_string(port)};
        if (std::system("command -v termux-chroot >/dev/null 2>&1") == 0) args.insert(args.begin(), "termux-chroot");
    } else {
        binary = "cloudflared";
        args = {"cloudflared", "tunnel", "--url", "http://127.0.0.1:" + std::to_string(port)};
    }

    if (std::system(("command -v " + binary + " >/dev/null 2>&1").c_str()) != 0) {
        std::cout << "[Dibs] " << binary << " is not installed. Termux: pkg install " << binary << "\n";
        return false;
    }

    TunnelSpec spec;
    spec.args = args;
    spec.quick = (mode == QUICK);
    spec.mcp_token = s.token;
    if (mode == NAMED) spec.env_token = s.tunnel_token;

    int fd = -1;
    const pid_t pid = spawn_tunnel(spec, fd);
    if (pid < 0) return false;
    tunnel_pid = pid;
    std::atexit(stop_tunnel);
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    std::signal(SIGHUP, on_signal);
    std::thread(tunnel_supervisor, spec, pid, fd).detach();

    if (mode == NAMED) {
        if (!s.public_host.empty()) print_public_link("https://" + s.public_host + "/mcp/" + s.token, true);
        else std::cout << "  ! Named tunnel started, but --public-host is not set.\n";
    } else if (mode == NGROK) {
        print_public_link("https://" + s.ngrok_domain + "/mcp/" + s.token, true);
    } else {
        std::cout << "  … opening quick tunnel, the link will appear in a few seconds" << std::endl;
    }
    return true;
}

static std::string env_string(const char* name) {
    const char* v = std::getenv(name);
    return (v && *v) ? std::string(v) : std::string();
}

// ============================================================================
// Terminal control panel
//   Type commands in the terminal where Dibs runs. No UI, just a prompt, so it stays light.
// ============================================================================

static const char* const BUILTIN_TOOLS[] = {
    "run_command", "read_file", "write_file", "list_dir", "fetch_url", "get_battery", "sys_info",
    "search_code", "debug_binary", "get_thermal", "start_job", "job_status", "stop_job", "list_jobs",
    "edit_file", "find_files", "notify"};

static std::atomic<long long> started_at{0};

struct PanelContext {
    const Settings* st;
    std::string host;
    int port;
    bool remote;
    bool tunnel;
};

static std::vector<std::string> split_words(const std::string& line) {
    std::vector<std::string> out;
    std::string cur;
    for (char ch : line) {
        if (std::isspace(static_cast<unsigned char>(ch))) { if (!cur.empty()) { out.push_back(cur); cur.clear(); } }
        else cur += ch;
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

static bool tool_exists(const std::string& name) {
    for (const char* b : BUILTIN_TOOLS) if (name == b) return true;
    for (const auto& e : extensions_snapshot()) if (e.name == name) return true;
    return false;
}

static void panel_help() {
    std::cout <<
        "  status              Dibs summary\n"
        "  ai                  AIs that talked to Dibs recently\n"
        "  tools               all tools, on or off\n"
        "  enable <tool>       turn a tool on\n"
        "  disable <tool>      turn a tool off (the AI can no longer see or use it)\n"
        "  ext                 extensions loaded from the extensions folder\n"
        "  ext reload          rescan the extensions folder now\n"
        "  jobs                background jobs\n"
        "  stop <id>           stop a background job\n"
        "  link                MCP links\n"
        "  token               show the access token\n"
        "  quit                stop Dibs\n";
}

static void panel_status(const PanelContext& ctx) {
    size_t running = 0, active_ai = 0, off = 0;
    {
        std::lock_guard<std::mutex> lock(jobs_mutex);
        for (const auto& kv : jobs) if (kv.second.state == "running") ++running;
    }
    {
        std::lock_guard<std::mutex> lock(clients_mutex);
        const long long now = unix_now();
        for (const auto& kv : clients) if (now - kv.second.last < 300) ++active_ai;
    }
    {
        std::lock_guard<std::mutex> lock(disabled_mutex);
        off = disabled_tools.size();
    }
    ui_row("Version", DIBS_VERSION);
    ui_row("Uptime", format_duration(unix_now() - started_at.load()));
    ui_row("Network", ctx.remote ? "ON   (devices on your Wi-Fi)" : "OFF  (this device only)");
    ui_row("AIs", std::to_string(active_ai) + " active in the last 5 minutes");
    ui_row("Extensions", std::to_string(extensions_snapshot().size()));
    ui_row("Tools off", std::to_string(off));
    ui_row("Jobs", std::to_string(running) + " running");
}

static void panel_ai() {
    std::lock_guard<std::mutex> lock(clients_mutex);
    if (clients.empty()) { std::cout << "  No AI has talked to Dibs yet.\n"; return; }
    const long long now = unix_now();
    for (const auto& kv : clients) {
        const ClientInfo& c = kv.second;
        const bool active = now - c.last < 300;
        std::cout << "  " << (active ? "●" : "○") << " " << (c.name.empty() ? "(unknown)" : c.name)
                  << "  " << c.ip << "  last " << format_duration(now - c.last) << " ago  calls " << c.calls << "\n";
        if (!c.agent.empty()) std::cout << "      " << c.agent << "\n";
    }
    std::cout << "  ● = active in the last 5 minutes\n";
}

static void panel_tools() {
    const auto line = [](const std::string& n) {
        std::cout << "  " << (tool_disabled(n) ? "[off] " : "[on]  ") << n << "\n";
    };
    std::cout << "  Built-in:\n";
    for (const char* b : BUILTIN_TOOLS) line(b);
    const auto exts = extensions_snapshot();
    if (!exts.empty()) { std::cout << "  Extensions:\n"; for (const auto& e : exts) line(e.name); }
}

static void panel_ext() {
    const auto exts = extensions_snapshot();
    if (exts.empty()) { std::cout << "  No extensions loaded.\n"; return; }
    for (const auto& e : exts)
        std::cout << "  " << e.name << "  (" << fs::path(e.source).filename().string() << ")\n";
}

static void panel_link(const PanelContext& ctx) {
    std::cout << "  Local:   http://" << ctx.host << ":" << ctx.port << "/mcp/" << ctx.st->token << "\n";
    std::lock_guard<std::mutex> lock(link_mutex);
    if (!public_link_value.empty()) std::cout << "  Public:  " << public_link_value << "\n";
    else if (ctx.tunnel) std::cout << "  Public:  (tunnel is still starting)\n";
    std::cout << "  Keep these private - they give full control of this device.\n";
}

static void panel_switch(const std::string& name, bool on) {
    std::lock_guard<std::mutex> lock(disabled_mutex);
    if (on) {
        if (!disabled_tools.erase(name)) { std::cout << "  '" << name << "' is not turned off.\n"; return; }
    } else {
        if (!tool_exists(name)) { std::cout << "  No tool named '" << name << "'. Type: tools\n"; return; }
        disabled_tools.insert(name);
    }
    save_disabled_tools();
    std::cout << "  " << name << " is now " << (on ? "ON" : "OFF") << "\n";
}

static void run_panel(const PanelContext& ctx, httplib::Server& svr, std::thread& server_thread) {
    {
        std::lock_guard<std::mutex> lock(out_mutex);
        std::cout << "  Control panel ready. Type 'help' for commands.\n" << std::flush;
    }
    std::string line;
    for (;;) {
        { std::lock_guard<std::mutex> lock(out_mutex); std::cout << "dibs> " << std::flush; }
        if (!std::getline(std::cin, line)) { std::cout << "\n"; svr.stop(); server_thread.join(); return; }
        const auto w = split_words(line);
        if (w.empty()) continue;
        const std::string cmd = to_lower(w[0]);
        if (cmd == "quit" || cmd == "exit" || cmd == "q") { svr.stop(); server_thread.join(); return; }

        std::lock_guard<std::mutex> lock(out_mutex);
        if (cmd == "help" || cmd == "?") panel_help();
        else if (cmd == "status") panel_status(ctx);
        else if (cmd == "ai") panel_ai();
        else if (cmd == "tools") panel_tools();
        else if (cmd == "enable" || cmd == "disable") {
            if (w.size() < 2) std::cout << "  Usage: " << cmd << " <tool>   (see: tools)\n";
            else panel_switch(w[1], cmd == "enable");
        }
        else if (cmd == "ext") {
            if (w.size() > 1 && to_lower(w[1]) == "reload") { ext_rescan_now = true; std::cout << "  Rescanning the extensions folder...\n"; }
            else panel_ext();
        }
        else if (cmd == "jobs") std::cout << job_list();
        else if (cmd == "stop") {
            if (w.size() < 2) std::cout << "  Usage: stop <job id>   (see: jobs)\n";
            else { bool err = false; const json a = {{"id", w[1]}}; std::cout << "  " << job_stop(a, err) << "\n"; }
        }
        else if (cmd == "link") panel_link(ctx);
        else if (cmd == "token") std::cout << "  " << ctx.st->token << "\n";
        else std::cout << "  Unknown command '" << cmd << "'. Type 'help'.\n";
        std::cout << std::flush;
    }
}

// ============================================================================
// main
// ============================================================================

int main(int argc, char** argv) {
    const char* host_env = std::getenv("DIBS_HOST");
    const char* port_env = std::getenv("DIBS_PORT");
    std::string host = (host_env && *host_env) ? host_env : "127.0.0.1";
    int port = 8080;
    if (port_env && *port_env) {
        try { port = std::stoi(port_env); } catch (...) { port = 8080; }
    }

    Settings st;
    load_settings_file(st);
    if (!env_string("DIBS_TUNNEL_TOKEN").empty()) st.tunnel_token = env_string("DIBS_TUNNEL_TOKEN");
    if (!env_string("DIBS_PUBLIC_HOST").empty()) st.public_host = normalize_host(env_string("DIBS_PUBLIC_HOST"));
    if (!env_string("DIBS_NGROK_DOMAIN").empty()) st.ngrok_domain = normalize_host(env_string("DIBS_NGROK_DOMAIN"));
    st.public_host = normalize_host(st.public_host);
    st.ngrok_domain = normalize_host(st.ngrok_domain);

    std::string explicit_token = env_string("DIBS_TOKEN");
    bool rotate_token = false;
    bool save_cfg = false;

    int want_network = (host_env && *host_env) ? (is_loopback(host) ? 0 : 1) : -1;
    int want_tunnel = -1;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "-h" || a == "--help") { print_help(); return 0; }
        else if (a == "--local") { want_network = 0; want_tunnel = 0; }
        else if (a == "--remote") { want_network = 1; }
        else if (a == "--tunnel") { want_tunnel = 1; if (want_network < 0) want_network = 0; }
        else if (a == "--no-tunnel") { want_tunnel = 0; }
        else if (a == "--host" && i + 1 < argc) { host = argv[++i]; want_network = is_loopback(host) ? 0 : 1; }
        else if (a == "--port" && i + 1 < argc) {
            try { port = std::stoi(argv[++i]); } catch (...) { std::cerr << "Invalid port\n"; return 1; }
        }
        else if (a == "--token" && i + 1 < argc) explicit_token = argv[++i];
        else if (a == "--reset-token") rotate_token = true;
        else if (a == "--tunnel-token" && i + 1 < argc) { st.tunnel_token = trim(argv[++i]); save_cfg = true; }
        else if (a == "--public-host" && i + 1 < argc) { st.public_host = normalize_host(argv[++i]); save_cfg = true; }
        else if (a == "--ngrok-domain" && i + 1 < argc) { st.ngrok_domain = normalize_host(argv[++i]); save_cfg = true; }
        else { std::cerr << "Unknown option: " << a << "\n"; print_help(); return 1; }
    }

    if (save_cfg) save_settings_file(st);

    fix_terminal();

    const bool interactive = isatty(STDIN_FILENO) != 0;
    if (interactive && (want_network < 0 || want_tunnel < 0)) {
        std::cout << "\n=== Dibs setup ===\n";
        if (want_network < 0)
            want_network = ask_yes_no("Allow other devices on your network (same Wi-Fi) to use Dibs?") ? 1 : 0;
        if (want_tunnel < 0)
            want_tunnel = ask_yes_no("Open Dibs to the internet with a public HTTPS link?") ? 1 : 0;
        std::cout << std::endl;
    }
    if (want_network < 0) want_network = 0;
    if (want_tunnel < 0) want_tunnel = 0;

    if (want_network == 1 && is_loopback(host)) host = "0.0.0.0";
    const bool remote = !is_loopback(host);

    if (!explicit_token.empty()) {
        if (explicit_token.size() < 16) { std::cerr << "[Dibs] --token must be at least 16 chars.\n"; return 1; }
        st.token = explicit_token;
    } else {
        st.token = load_or_create_token(rotate_token);
    }

    load_disabled_tools();
    load_extensions();
    jobs_init();

    httplib::Server svr_http;
    svr_http.set_payload_max_length(16 * 1024 * 1024);

    auto setup_routes = [&st](auto& server) {
        // ---- MCP ----
        server.Post(R"(/mcp(/.*)?)", [&st](const httplib::Request& req, httplib::Response& res) {
            res.set_header("Cache-Control", "no-store");
            res.set_header("X-Content-Type-Options", "nosniff");
            const auto reject = [&res](int status, const char* message) {
                res.status = status;
                res.set_content(std::string("{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32001,\"message\":\"") + message + "\"}}", "application/json");
            };
            if (req.has_header("Origin")) { reject(403, "Browser requests not allowed"); return; }
            if (!host_allowed(req.get_header_value("Host"), st)) { reject(403, "Host not allowed"); return; }
            if (too_many_failures(req.remote_addr)) { reject(429, "Too many failed attempts"); return; }
            if (!is_authorized_mcp(req, st.token)) { record_failure(req.remote_addr); reject(401, "Unauthorized"); return; }
            std::string content_type = req.get_header_value("Content-Type");
            const size_t content_type_params = content_type.find(';');
            if (content_type_params != std::string::npos) content_type.resize(content_type_params);
            std::transform(content_type.begin(), content_type.end(), content_type.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (trim(content_type) != "application/json") { reject(415, "Content-Type must be application/json"); return; }
            try {
                const json request = json::parse(req.body);
                note_client(req, request);
                const json response = process_mcp_request(request);
                if (response.is_null()) { res.status = 202; res.set_content("", "application/json"); return; }
                res.set_content(response.dump(), "application/json");
            } catch (const json::exception&) {
                res.status = 400;
                res.set_content("{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32700,\"message\":\"Parse error\"}}", "application/json");
            } catch (const std::exception& e) {
                res.status = 500;
                res.set_content(json{{"error", e.what()}}.dump(), "application/json");
            }
        });

        // ---- /mcp with any other method: 405 (this server answers POST only) ----
        const auto method_not_allowed = [](const httplib::Request&, httplib::Response& res) {
            res.status = 405;
            res.set_header("Allow", "POST");
            res.set_header("Cache-Control", "no-store");
            res.set_content("{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32000,\"message\":\"Method not allowed\"}}", "application/json");
        };
        server.Get(R"(/mcp(/.*)?)", method_not_allowed);
        server.Delete(R"(/mcp(/.*)?)", method_not_allowed);

        // ---- Catch all ----
        server.Get(R"(.*)", [](const httplib::Request& req, httplib::Response& res) {
            res.status = 404;
            res.set_content("404 Not Found: " + req.path + "\n\nThis is Dibs. Did you mean to go to /mcp/<token>?", "text/plain");
        });
    };

    setup_routes(svr_http);

    const std::string shown_host = (host == "0.0.0.0") ? "127.0.0.1" : host;
    std::cout << "\n  " << UI_LINE << "\n  Dibs v" << DIBS_VERSION << "\n  " << UI_LINE << "\n";
    ui_row("Status", "● running");
    ui_row("Network", remote ? "ON   (devices on your Wi-Fi)" : "OFF  (this device only)");
    ui_row("Internet", want_tunnel == 1 ? "ON   (opening tunnel...)" : "OFF");
    ui_row("MCP URL", "http://" + shown_host + ":" + std::to_string(port) + "/mcp/" + st.token);
    ui_row("Token", st.token);
    std::cout << "  " << UI_LINE << "\n"
              << "  The MCP URL (with token) is for the AI client only.\n"
              << std::endl;

    if (want_tunnel == 1) start_tunnel(port, st);

    started_at = unix_now();
    // The server runs in its own thread so the main thread can read panel commands.
    std::thread server_thread([&svr_http, host, port]() {
        if (!svr_http.listen(host.c_str(), port)) {
            std::cerr << "[Dibs] Failed to bind " << host << ":" << port << std::endl;
            stop_tunnel();
            _exit(1);
        }
    });
    if (interactive) {
        const PanelContext ctx{&st, shown_host, port, remote, want_tunnel == 1};
        run_panel(ctx, svr_http, server_thread);
    } else {
        server_thread.join();  // started in the background (no terminal): just serve
    }
    return 0;
}