// SPDX-License-Identifier: GPL-2.0-only
// RTL8852AE (10EC:8852) M1 hardware probe: read-only identity/CV, or
// power-on -> eFuse/phycap readback -> power-off.  The early sequences live in
// rtw8852a_early.cpp; this file only owns the command line, logging and the
// safety cleanup around probe_chip().
#include "rtw89_proxy.h"
#include "rtw8852a_early.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

namespace {

constexpr std::uint16_t kVendor = 0x10EC;
constexpr std::uint16_t kDevice = 0x8852;

std::string hex4(std::uint16_t value) {
    char text[5]{};
    std::snprintf(text, sizeof(text), "%04x", static_cast<unsigned>(value));
    return text;
}

std::string hex8(std::uint32_t value) {
    char text[9]{};
    std::snprintf(text, sizeof(text), "%08x", static_cast<unsigned>(value));
    return text;
}

void append_identity(const Rtw89Proxy& proxy, const rtw89::ax::Logger& log) {
    const std::string line =
        "rtw8852a: PCI " + hex4(proxy.vendor()) + ":" + hex4(proxy.device()) +
        " subsystem " + hex8(proxy.subsystem_id()) +
        " BAR len " + std::to_string(proxy.bar_len()) + " bytes (0x" +
        hex8(proxy.bar_len()) + ")";
    log(line);
}

// Opens the only supported vendor (Realtek), reports what the proxy actually
// holds, then requires RTL8852AE.  The full subsystem is logged for the bench
// record but is deliberately not a match condition here.
bool open_rtl8852ae(Rtw89Proxy& proxy, const rtw89::ax::Logger& log, std::string& error) {
    std::string open_error;
    if (!proxy.open_any(open_error)) {
        error = "cannot open a Realtek register-proxy interface: " + open_error;
        return false;
    }
    append_identity(proxy, log);
    if (proxy.vendor() != kVendor || proxy.device() != kDevice) {
        error = "register proxy holds " + hex4(proxy.vendor()) + ":" + hex4(proxy.device()) +
                ", expected 10ec:8852";
        return false;
    }
    return true;
}

int run_id(const rtw89::ax::Logger& log) {
    Rtw89Proxy proxy;
    rtw89::ax::EarlyState state;
    std::string error;
    if (!open_rtl8852ae(proxy, log, error) ||
        !rtw89::ax::read_chip_ver(proxy, state, error, log)) {
        log("rtw8852a: " + error);
        log("RESULT failed after id: " + error);
        return 1;
    }
    log("rtw8852a: CV " + std::string(rtw89::ax::cv_name(state.cv)) + " (" +
         std::to_string(static_cast<unsigned>(state.cv)) + ")");
    log("RESULT ok: reached id");
    return 0;
}

int run_efuse(const rtw89::ax::Logger& log) {
    Rtw89Proxy proxy;
    std::string error;
    if (!open_rtl8852ae(proxy, log, error)) {
        log("rtw8852a: " + error);
        log("RESULT failed: " + error);
        return 1;
    }

    rtw89::ax::EarlyState state;
    std::string failure;
    bool ok = rtw89::ax::probe_chip(proxy, state, failure, log);
    if (!ok) {
        // probe_chip already powers off after a successful power-on, including
        // when read_efuse fails.  It returns before that cleanup if power-on
        // itself fails (and leaves powered=true if its power-off failed), so
        // the probe makes one unconditional safety attempt on every failure.
        log("rtw8852a: probe failed: " + failure + "; ensuring power-off");
        std::string cleanup_error;
        if (rtw89::ax::power_off(proxy, state, cleanup_error, log)) {
            log("rtw8852a: safety power_off complete");
        } else {
            log("rtw8852a: safety power_off failed: " + cleanup_error);
            failure += "; safety power_off failed: " + cleanup_error;
        }
    }

    log(rtw89::ax::describe(state));
    if (!ok) {
        log("RESULT failed: " + failure);
        return 1;
    }
    log("RESULT ok: reached efuse");
    return 0;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    enum class Command { None, Id, Efuse };
    Command command = Command::None;
    bool log_set = false;
    std::filesystem::path log_path;
    for (int i = 1; i < argc; ++i) {
        const std::wstring_view arg(argv[i]);
        if (arg == L"--log") {
            if (log_set || ++i == argc) {
                std::fputs("usage: rtw8852aprobe <id|efuse> [--log FILE]\n", stderr);
                return 2;
            }
            log_path = argv[i];
            log_set = true;
        } else if (arg == L"id" && command == Command::None) {
            command = Command::Id;
        } else if (arg == L"efuse" && command == Command::None) {
            command = Command::Efuse;
        } else {
            std::fputs("usage: rtw8852aprobe <id|efuse> [--log FILE]\n", stderr);
            return 2;
        }
    }
    if (command == Command::None) {
        std::fputs("usage: rtw8852aprobe <id|efuse> [--log FILE]\n", stderr);
        return 2;
    }

    std::ofstream log_file;
    if (log_set) {
        log_file.open(log_path, std::ios::app);
        if (!log_file) {
            std::fputs("rtw8852aprobe: could not open --log file for append\n", stderr);
            return 2;
        }
    }
    const auto started = std::chrono::steady_clock::now();
    const auto log = [&](const std::string& line) {
        const double elapsed =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        char stamp[32]{};
        std::snprintf(stamp, sizeof(stamp), "[%8.3f] ", elapsed);
        std::printf("%s%s\n", stamp, line.c_str());
        std::fflush(stdout);
        if (log_file) log_file << stamp << line << std::endl;
    };

    return command == Command::Id ? run_id(log) : run_efuse(log);
}
