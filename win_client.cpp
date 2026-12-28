// GameInstaller.exe - the Windows client, C++ and one file to ship.
//
// Same launcher page, same manifest, same parts as the Linux tools; the Windows
// differences live in win_compat.hpp (sockets as descriptors, CreateProcess in
// place of fork, console Ctrl-C in place of signals).
//
//   GameInstaller.exe --pack <folder> <out> <part-mb>
//   GameInstaller.exe --install <manifest> <folder>
//   GameInstaller.exe --version

#ifndef _WIN32
int main() {
    return 0;  // the Linux build uses stream_install and pack_game instead
}
#else

#include "win_compat.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

constexpr const char* kVersion = "0.1.0";
constexpr const char* kStateFile = ".stream-install.state";
constexpr const char* kProgressFile = ".stream-install.progress";

// ---------------------------------------------------------------- http glue ---
//
// WinHTTP rather than libcurl: it ships with Windows, speaks TLS through schannel,
// follows the redirect to the asset host, and keeps the download a stream - which
// is all this needs, and it keeps the exe free of third-party DLLs.

#include <winhttp.h>

struct HttpClient {
    HINTERNET session = nullptr;
    HttpClient() {
        session = WinHttpOpen(L"GameInstaller/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                              WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (session != nullptr) {
            DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
            WinHttpSetOption(session, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof policy);
        }
    }
    ~HttpClient() {
        if (session != nullptr) WinHttpCloseHandle(session);
    }
};

std::wstring widen(const std::string& text) {
    if (text.empty()) return L"";
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    std::wstring wide(static_cast<size_t>(size > 0 ? size - 1 : 0), L'\0');
    if (size > 0) MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, wide.data(), size);
    return wide;
}

using BodySink = std::function<size_t(const char*, size_t)>;

bool http_get(const std::string& url, uint64_t from, const BodySink& sink, int* status_out = nullptr) {
    const bool secure = url.rfind("https://", 0) == 0;
    const size_t host_start = url.find("://");
    if (host_start == std::string::npos) return false;
    const size_t path_start = url.find('/', host_start + 3);
    std::string host = url.substr(host_start + 3, path_start - host_start - 3);
    const std::string path = path_start == std::string::npos ? "/" : url.substr(path_start);
    INTERNET_PORT port = secure ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT;
    const size_t colon = host.rfind(':');
    if (colon != std::string::npos && colon + 1 < host.size()) {
        const int parsed = std::atoi(host.substr(colon + 1).c_str());
        if (parsed > 0 && parsed <= 65535) port = static_cast<INTERNET_PORT>(parsed);
        host = host.substr(0, colon);
    }

    HttpClient client;
    if (client.session == nullptr) return false;
    HINTERNET connection = WinHttpConnect(client.session, widen(host).c_str(), port, 0);
    if (connection == nullptr) return false;
    HINTERNET request = WinHttpOpenRequest(connection, L"GET", widen(path).c_str(), nullptr,
                                           WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                           secure ? WINHTTP_FLAG_SECURE : 0);
    if (request == nullptr) {
        WinHttpCloseHandle(connection);
        return false;
    }
    if (from > 0) {
        const std::wstring range = L"Range: bytes=" + std::to_wstring(from) + L"-";
        WinHttpAddRequestHeaders(request, range.c_str(), static_cast<DWORD>(-1),
                                 WINHTTP_ADDREQ_FLAG_ADD);
    }
    bool ok = WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                 WINHTTP_NO_REQUEST_DATA, 0, 0, 0) != FALSE &&
              WinHttpReceiveResponse(request, nullptr) != FALSE;
    if (ok && status_out != nullptr) {
        DWORD code = 0;
        DWORD size = sizeof code;
        WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &code, &size, WINHTTP_NO_HEADER_INDEX);
        *status_out = static_cast<int>(code);
    }
    while (ok) {
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(request, &available)) {
            ok = false;
            break;
        }
        if (available == 0) break;
        std::string chunk(available, '\0');
        DWORD read = 0;
        if (!WinHttpReadData(request, chunk.data(), available, &read) || read == 0) {
            ok = false;
            break;
        }
        chunk.resize(read);
        if (sink(chunk.data(), chunk.size()) != chunk.size()) {
            ok = false;
            break;
        }
    }
    WinHttpCloseHandle(request);
    WinHttpCloseHandle(connection);
    return ok;
}

std::string fetch_text(const std::string& url) {
    std::string body;
    http_get(url, 0, [&](const char* data, size_t size) {
        body.append(data, size);
        return size;
    });
    return body;
}

std::string human(uint64_t bytes) {
    static const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    double value = static_cast<double>(bytes);
    int unit = 0;
    while (value >= 1024.0 && unit < 4) {
        value /= 1024.0;
        ++unit;
    }
    char buffer[64];
    std::snprintf(buffer, sizeof buffer, "%.2f %s", value, units[unit]);
    return buffer;
}

constexpr size_t kTarBlock = 512;

// A tar member header identifies itself: ustar magic plus a checksum over the
// block with the checksum field read as spaces.
bool is_tar_header(const char* block) {
    if (std::memcmp(block + 257, "ustar", 5) != 0) return false;
    uint64_t stored = 0;
    bool digits = false;
    for (int i = 148; i < 156; ++i) {
        const char c = block[i];
        if (c == '\0' || c == ' ') break;
        if (c < '0' || c > '7') return false;
        digits = true;
        stored = stored * 8 + static_cast<uint64_t>(c - '0');
    }
    if (!digits) return false;
    uint64_t sum = 0;
    for (int i = 0; i < 512; ++i) {
        sum += (i >= 148 && i < 156) ? ' ' : static_cast<unsigned char>(block[i]);
    }
    return sum == stored;
}

// Watches the bytes on their way to tar and remembers where the last member
// started, so a resumed stream lands on a real member boundary (including the
// GNU LongLink block that carries a long name).
class TarScanner {
public:
    void begin_part(int part, uint64_t start_offset) {
        part_ = part;
        block_start_ = start_offset;
        filled_ = 0;
        pending_ = 0;
    }

    void feed(const char* data, size_t size) {
        while (size > 0) {
            const size_t take = std::min(size, kTarBlock - filled_);
            std::memcpy(block_.data() + filled_, data, take);
            filled_ += take;
            data += take;
            size -= take;
            if (filled_ == kTarBlock) {
                if (pending_ > 0) {
                    --pending_;
                } else if (is_tar_header(block_.data())) {
                    best_part_ = part_;
                    best_offset_ = block_start_;
                    have_ = true;
                    const char type = block_[156];
                    if (type == 'L' || type == 'K') {
                        char size_field[13] = {};
                        std::memcpy(size_field, block_.data() + 124, 12);
                        const uint64_t bytes = std::strtoull(size_field, nullptr, 8);
                        pending_ = (bytes + kTarBlock - 1) / kTarBlock + 1;
                    }
                }
                block_start_ += kTarBlock;
                filled_ = 0;
            }
        }
    }

    bool have() const { return have_; }
    int part() const { return best_part_; }
    uint64_t offset() const { return best_offset_; }

private:
    std::array<char, kTarBlock> block_ {};
    size_t filled_ = 0;
    uint64_t block_start_ = 0;
    size_t pending_ = 0;
    int part_ = 0;
    int best_part_ = -1;
    uint64_t best_offset_ = 0;
    bool have_ = false;
};

void save_resume(const fs::path& target, int part, uint64_t offset, bool keep);

struct FeedContext {
    FILE* tar_stdin = nullptr;
    uint64_t received = 0;
    uint64_t total = 0;
    size_t part = 0;
    size_t parts = 0;
    std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point last = started;
    uint64_t last_bytes = 0;
    double smoothed = 0.0;
    bool line_open = false;
    int line_last = 0;
    TarScanner scanner;
    fs::path target;
    bool keep = false;
};

std::string clock_text(double seconds) {
    if (!(seconds > 0.0) || !std::isfinite(seconds)) return "--";
    const long whole = static_cast<long>(seconds);
    char buffer[32];
    if (whole >= 3600)
        std::snprintf(buffer, sizeof buffer, "%ld:%02ld:%02ld", whole / 3600, (whole / 60) % 60,
                      whole % 60);
    else
        std::snprintf(buffer, sizeof buffer, "%02ld:%02ld", whole / 60, whole % 60);
    return buffer;
}

int console_width() {
    CONSOLE_SCREEN_BUFFER_INFO info;
    if (GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &info) &&
        info.srWindow.Right >= info.srWindow.Left) {
        return std::max(40, static_cast<int>(info.srWindow.Right - info.srWindow.Left + 1));
    }
    return 80;
}

void render_progress(FeedContext& context) {
    const double fraction =
        context.total > 0 ? std::min(1.0, static_cast<double>(context.received) /
                                              static_cast<double>(context.total))
                          : 0.0;
    const double remaining =
        context.total > context.received ? static_cast<double>(context.total - context.received)
                                         : 0.0;
    const std::string eta_text =
        (context.smoothed > 0.0 && remaining > 0.0) ? clock_text(remaining / context.smoothed)
                                                    : "--";
    char percent[16];
    std::snprintf(percent, sizeof percent, "%5.1f%%", fraction * 100.0);
    const std::string rate = human(static_cast<uint64_t>(context.smoothed)) + "/s";
    const std::string amounts = human(context.received) + " / " + human(context.total);
    const std::string part = "part " + std::to_string(context.part) + "/" +
                             std::to_string(context.parts);
    const int width = console_width() - 1;

    std::string line;
    const int bars[] = {24, 18, 12, 8, 4};
    for (int bar_width : bars) {
        const int filled = static_cast<int>(fraction * bar_width);
        std::string bar(static_cast<size_t>(std::max(0, filled)), '#');
        bar.append(static_cast<size_t>(std::max(0, bar_width - filled)), '-');
        const std::string head = "  [" + bar + "] " + percent + "  " + amounts + "  " + rate;
        const std::string full = head + "  ETA " + eta_text + "  " + part;
        const std::string no_part = head + "  ETA " + eta_text;
        const std::string bare = head;
        if (static_cast<int>(full.size()) <= width) {
            line = full;
            break;
        }
        if (static_cast<int>(no_part.size()) <= width) {
            line = no_part;
            break;
        }
        if (static_cast<int>(bare.size()) <= width) {
            line = bare;
            break;
        }
        line = bare;
    }
    if (static_cast<int>(line.size()) > width) line.resize(static_cast<size_t>(width));
    std::cout << "\r" << line;
    const int pad = context.line_last - static_cast<int>(line.size());
    if (pad > 0) std::cout << std::string(static_cast<size_t>(pad), ' ');
    std::cout << std::flush;
    context.line_last = static_cast<int>(line.size());
    context.line_open = true;
}

bool stream_url_into(const std::string& url, uint64_t from, FeedContext& context) {
    return http_get(url, from, [&](const char* data, size_t size) {
        if (context.tar_stdin != nullptr && size > 0) {
            std::fwrite(data, 1, size, context.tar_stdin);
            std::fflush(context.tar_stdin);
        }
        context.scanner.feed(data, size);
        context.received += size;
        const auto now = std::chrono::steady_clock::now();
        const double elapsed = std::chrono::duration<double>(now - context.last).count();
        if (elapsed >= 0.2) {
            const double instant =
                static_cast<double>(context.received - context.last_bytes) / elapsed;
            context.smoothed =
                context.smoothed <= 0.0 ? instant : context.smoothed * 0.7 + instant * 0.3;
            context.last = now;
            context.last_bytes = context.received;
            render_progress(context);
            if (context.scanner.have())
                save_resume(context.target, context.scanner.part(), context.scanner.offset(),
                            context.keep);
        }
        return size;
    });
}

// ------------------------------------------------------------------- state ---

struct ResumePoint {
    int part = 0;
    uint64_t offset = 0;
    bool keep_part = false;
};

ResumePoint load_resume(const fs::path& target) {
    ResumePoint point;
    std::ifstream in(target / kStateFile);
    if (!in) return point;
    std::string line;
    while (std::getline(in, line)) {
        const size_t space = line.find(' ');
        if (space == std::string::npos) continue;
        const std::string key = line.substr(0, space);
        const std::string value = line.substr(space + 1);
        if (key == "part") point.part = std::atoi(value.c_str());
        if (key == "offset") point.offset = std::strtoull(value.c_str(), nullptr, 10);
        if (key == "keep") point.keep_part = value == "1";
    }
    return point;
}

void save_resume(const fs::path& target, int part, uint64_t offset, bool keep) {
    std::ofstream out(target / kStateFile, std::ios::trunc);
    out << "stream-install 1\npart " << part << "\noffset " << offset << "\nkeep "
        << (keep ? 1 : 0) << "\n";
}

bool keep_part_enabled(const fs::path& target) {
    std::error_code error;
    return fs::exists(target / ".stream-install.keep", error) && !error;
}

// ------------------------------------------------------------------- tar ---

bool run_tar(const fs::path& folder, FILE** tar_stdout, win::Child& child) {
    SECURITY_ATTRIBUTES security {};
    security.nLength = sizeof security;
    security.bInheritHandle = TRUE;
    HANDLE read_end = INVALID_HANDLE_VALUE;
    HANDLE write_end = INVALID_HANDLE_VALUE;
    if (!CreatePipe(&read_end, &write_end, &security, 1 << 20)) return false;
    SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0);

    std::string command = "tar.exe -cf - -b 512 --numeric-owner -C \"" +
                          folder.string() + "\" .";
    STARTUPINFOA startup {};
    startup.cb = sizeof startup;
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdOutput = write_end;
    startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

    std::vector<char> buffer(command.begin(), command.end());
    buffer.push_back('\0');
    if (!CreateProcessA(nullptr, buffer.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr,
                        &startup, &child.info)) {
        CloseHandle(read_end);
        CloseHandle(write_end);
        return false;
    }
    child.started = true;
    CloseHandle(write_end);
    *tar_stdout = _fdopen(_open_osfhandle(reinterpret_cast<intptr_t>(read_end), _O_BINARY), "rb");
    return *tar_stdout != nullptr;
}

std::string expand(const std::string& path) {
    if (path.empty() || path[0] != '~' || (path.size() > 1 && path[1] != '\\' && path[1] != '/')) {
        return path;
    }
    const char* home = std::getenv("USERPROFILE");
    return std::string(home == nullptr ? "." : home) + path.substr(1);
}

// ------------------------------------------------------------------- pack ---

int do_pack(const std::string& folder_argument, const std::string& out_argument,
            int part_mb) {
    const fs::path folder = fs::absolute(expand(folder_argument));
    const fs::path out = fs::absolute(expand(out_argument));
    std::error_code error;
    if (!fs::is_directory(folder, error)) {
        std::cerr << "Error: " << folder.string() << " is not a folder" << std::endl;
        return 1;
    }
    fs::create_directories(out, error);

    win::Child tar;
    FILE* stream = nullptr;
    if (!run_tar(folder, &stream, tar) || stream == nullptr) {
        std::cerr << "Error: cannot run tar.exe" << std::endl;
        return 1;
    }

    const uint64_t part_bytes = static_cast<uint64_t>(std::max(1, part_mb)) << 20;
    std::vector<json> parts;
    uint64_t archive_bytes = 0;
    FILE* part = nullptr;
    uint64_t written = 0;
    int index = 0;

    char buffer[1 << 16];
    size_t got = 0;
    while ((got = std::fread(buffer, 1, sizeof buffer, stream)) > 0) {
        size_t offset = 0;
        while (offset < got) {
            if (part == nullptr) {
                char name[64];
                std::snprintf(name, sizeof name, "game_data.tar.%03d", index);
                const fs::path path = out / name;
                part = std::fopen(path.string().c_str(), "wb");
                if (part == nullptr) {
                    std::cerr << "Error: cannot write " << path.string() << std::endl;
                    return 1;
                }
                parts.push_back({{"name", name}, {"size_bytes", 0}});
                written = 0;
                ++index;
            }
            const size_t room = static_cast<size_t>(part_bytes - written);
            const size_t take = std::min(room, got - offset);
            std::fwrite(buffer + offset, 1, take, part);
            written += take;
            archive_bytes += take;
            offset += take;
            if (written >= part_bytes) {
                std::fclose(part);
                parts.back()["size_bytes"] = written;
                std::cout << "  game_data.tar." << (index - 1) << "  " << human(written)
                          << std::endl;
                part = nullptr;
            }
        }
    }
    if (part != nullptr) {
        std::fclose(part);
        parts.back()["size_bytes"] = written;
        std::cout << "  game_data.tar." << (index - 1) << "  " << human(written) << std::endl;
    }
    std::fclose(stream);
    const int code = win::wait_for(tar);
    if (code != 0 || parts.empty()) {
        std::cerr << "Error: tar.exe exited with " << code << std::endl;
        return 1;
    }

    json manifest = {
        {"format", 4},
        {"patch", false},
        {"target_version", ""},
        {"game_title", folder.filename().string()},
        {"archive_bytes", archive_bytes},
        {"total_uncompressed_bytes", archive_bytes},
        {"archive_parts", parts},
        {"structure", json::array()},
        {"symlinks", json::array()},
        {"removed", json::array()},
    };
    std::ofstream handle(out / "game_installer.json");
    handle << manifest.dump(2) << std::endl;
    std::cout << "\n  packed into " << parts.size() << " part(s), " << human(archive_bytes)
              << "  -> " << (out / "game_installer.json").string() << std::endl;
    return 0;
}

// ---------------------------------------------------------------- install ---

int do_install(const std::string& source, const std::string& target_argument) {
    json manifest;
    std::string text;
    if (source.rfind("http://", 0) == 0 || source.rfind("https://", 0) == 0) {
        text = fetch_text(source);
    } else {
        std::ifstream in(expand(source));
        std::stringstream buffer;
        buffer << in.rdbuf();
        text = buffer.str();
    }
    if (text.empty()) {
        std::cerr << "Error: cannot read the manifest" << std::endl;
        return 1;
    }
    try {
        manifest = json::parse(text);
    } catch (const json::exception& error) {
        std::cerr << "Error: manifest is not valid JSON: " << error.what() << std::endl;
        return 1;
    }

    const fs::path target = fs::absolute(expand(target_argument));
    fs::create_directories(target);
    const std::string title = manifest.value("game_title", std::string("the game"));
    uint64_t total = manifest.value("archive_bytes",
                                    manifest.value("total_uncompressed_bytes", uint64_t {0}));
    const bool keep = keep_part_enabled(target);

    std::string base = source;
    const size_t slash = base.find_last_of('/');
    if (slash != std::string::npos) base = base.substr(0, slash + 1);

    std::vector<std::string> urls;
    std::vector<uint64_t> sizes;
    for (const auto& entry : manifest["archive_parts"]) {
        const std::string name = entry.is_object() ? entry.value("name", std::string())
                                                   : entry.get<std::string>();
        urls.push_back(base + name);
        sizes.push_back(entry.is_object() ? entry.value("size_bytes", uint64_t {0}) : 0);
    }
    if (urls.empty()) {
        std::cerr << "Error: the manifest lists no parts" << std::endl;
        return 1;
    }
    if (total == 0) {
        for (const uint64_t size : sizes) total += size;
    }

    ResumePoint resume = load_resume(target);
    if (resume.part >= static_cast<int>(urls.size())) resume = ResumePoint {};

    std::cout << "\n  " << title << "  " << human(total) << "  " << urls.size() << " part(s)"
              << std::endl;
    if (resume.part > 0 || resume.offset > 0) {
        std::cout << "  resuming at part " << (resume.part + 1) << ", byte " << resume.offset
                  << std::endl;
    }

    win::Child tar;
    win::spawn(tar, "tar.exe",
               {"-xf", "-", "-b", "512", "--no-same-owner", "--no-same-permissions",
                "-C", target.string()},
               true);
    if (!tar.started) {
        std::cerr << "Error: cannot run tar.exe" << std::endl;
        return 1;
    }
    FILE* tar_stdin = _fdopen(win::stdin_fd(tar), "wb");

    FeedContext context;
    context.tar_stdin = tar_stdin;
    context.total = total;
    context.target = target;
    context.keep = keep;
    std::ofstream progress(target / kProgressFile, std::ios::trunc);

    for (size_t index = 0; index < urls.size(); ++index) {
        if (static_cast<int>(index) < resume.part) {
            context.received += sizes[index];
            continue;
        }
        const uint64_t from = static_cast<int>(index) == resume.part ? resume.offset : 0;
        context.part = index + 1;
        context.parts = urls.size();
        context.scanner.begin_part(static_cast<int>(index), from);
        render_progress(context);
        if (!stream_url_into(urls[index], from, context)) {
            if (context.line_open) std::cout << std::endl;
            std::cerr << "  that part failed; rerun to resume" << std::endl;
            std::fclose(tar_stdin);
            win::terminate(static_cast<int>(tar.info.dwProcessId));
            return 1;
        }
        context.last = std::chrono::steady_clock::now();
        context.last_bytes = context.received;
        int tar_status = 0;
        if (win::wait_for_any(tar, &tar_status) != 0) {
            if (context.line_open) std::cout << std::endl;
            std::cerr << "Error: tar.exe exited with " << (tar_status >> 8) << std::endl;
            save_resume(target, static_cast<int>(index) + 1, 0, keep);
            std::fclose(tar_stdin);
            return 1;
        }
        progress.seekp(0);
        progress << "downloaded " << context.received << "\ntotal " << total << "\n";
        progress.flush();
    }
    if (context.line_open) std::cout << std::endl;

    std::fclose(tar_stdin);
    const int code = win::wait_for(tar);
    if (code != 0) {
        std::cerr << "\nError: tar.exe exited with " << code << std::endl;
        return 1;
    }

    std::string next_name = manifest.value("next", std::string());
    while (!next_name.empty()) {
        const std::string next_url = base + next_name;
        std::string next_text;
        if (next_url.rfind("http://", 0) == 0 || next_url.rfind("https://", 0) == 0) {
            next_text = fetch_text(next_url);
        } else {
            std::ifstream in(expand(next_url));
            std::stringstream buffer;
            buffer << in.rdbuf();
            next_text = buffer.str();
        }
        if (next_text.empty()) {
            std::cerr << "Error: cannot read the update manifest " << next_name << std::endl;
            return 1;
        }
        json update;
        try {
            update = json::parse(next_text);
        } catch (const json::exception& error) {
            std::cerr << "Error: update manifest is not valid JSON: " << error.what() << std::endl;
            return 1;
        }
        const std::string version = update.value("target_version", next_name);
        std::cout << "\n  applying update " << version << std::endl;

        for (const auto& removed : update.value("removed", json::array())) {
            if (!removed.is_string()) continue;
            std::error_code rm_error;
            fs::remove_all(target / removed.get<std::string>(), rm_error);
        }

        std::vector<std::string> up_urls;
        uint64_t up_total = 0;
        for (const auto& entry : update["archive_parts"]) {
            const std::string name = entry.is_object() ? entry.value("name", std::string())
                                                       : entry.get<std::string>();
            up_urls.push_back(base + name);
            up_total += entry.is_object() ? entry.value("size_bytes", uint64_t {0}) : 0;
        }
        if (up_urls.empty()) {
            std::cerr << "Error: update " << version << " lists no parts" << std::endl;
            return 1;
        }

        win::Child up_tar;
        win::spawn(up_tar, "tar.exe",
                   {"-xf", "-", "-b", "512", "--no-same-owner", "--no-same-permissions",
                    "-C", target.string()},
                   true);
        if (!up_tar.started) {
            std::cerr << "Error: cannot run tar.exe" << std::endl;
            return 1;
        }
        FILE* up_stdin = _fdopen(win::stdin_fd(up_tar), "wb");
        FeedContext up_context;
        up_context.tar_stdin = up_stdin;
        up_context.total = up_total;
        for (size_t index = 0; index < up_urls.size(); ++index) {
            up_context.part = index + 1;
            up_context.parts = up_urls.size();
            render_progress(up_context);
            if (!stream_url_into(up_urls[index], 0, up_context)) {
                if (up_context.line_open) std::cout << std::endl;
                std::cerr << "  update part failed; rerun to resume" << std::endl;
                std::fclose(up_stdin);
                win::terminate(static_cast<int>(up_tar.info.dwProcessId));
                return 1;
            }
            up_context.last = std::chrono::steady_clock::now();
            up_context.last_bytes = up_context.received;
            progress.seekp(0);
            progress << "downloaded " << up_context.received << "\ntotal " << up_total << "\n";
            progress.flush();
        }
        if (up_context.line_open) std::cout << std::endl;
        std::fclose(up_stdin);
        const int up_code = win::wait_for(up_tar);
        if (up_code != 0) {
            std::cerr << "Error: tar.exe exited with " << up_code << std::endl;
            return 1;
        }
        next_name = update.value("next", std::string());
    }

    progress.close();
    std::error_code ignored;
    fs::remove(target / kStateFile, ignored);
    fs::remove(target / kProgressFile, ignored);
    std::cout << "\n\n  " << title << " is ready to play  ->  " << target.string() << std::endl;
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<std::string> args(argv + 1, argv + argc);
    std::string mode = args.empty() ? "" : args[0];

    if (mode == "--version") {
        std::cout << "GameInstaller " << kVersion << std::endl;
        return 0;
    }
    if (mode == "--pack") {
        if (args.size() < 4) {
            std::cerr << "usage: GameInstaller.exe --pack <folder> <out> <part-mb>" << std::endl;
            return 2;
        }
        return do_pack(args[1], args[2], std::atoi(args[3].c_str()));
    }
    if (mode == "--install") {
        if (args.size() < 3) {
            std::cerr << "usage: GameInstaller.exe --install <manifest> <folder>" << std::endl;
            return 2;
        }
        return do_install(args[1], args[2]);
    }
    std::cout << "GameInstaller " << kVersion << "\n"
              << "  --pack <folder> <out> <part-mb>\n"
              << "  --install <manifest> <folder>\n";
    return 0;
}

#endif  // _WIN32
