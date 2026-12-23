// SPDX-License-Identifier: GPL-2.0-only
// RTL8852AE (10EC:8852) hardware probe: M1 identity/CV or power-on -> eFuse ->
// power-off; M2 adds fw (AX DMA -> FWDL -> WCPU ready), M3/P4 adds mac
// (AX MAC initialization and firmware H2C/ACK checks), M4 adds phy (runtime
// BB/RF/NCTL ELM, RF firmware pages, reset/NCTL/TX-power reference).  Hardware
// sequences live in the rtw8852a_* modules; this file owns the command line,
// logging and failure-safe cleanup.
#include "rtw89_proxy.h"
#include "rtw8852a_early.h"
#include "rtw8852a_dma.h"
#include "rtw8852a_mac.h"
#include "rtw8852a_phy.h"
#include "rtw89_fw.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>

namespace {

constexpr std::uint16_t kVendor = 0x10EC;
constexpr std::uint16_t kDevice = 0x8852;
constexpr auto kUsage =
    "usage: rtw8852aprobe <id|efuse|fw|mac|phy> [--log FILE]\n"
    "       rtw8852aprobe <fw|mac|phy> [--fw-dir DIR] [--log FILE]\n"
    "       rtw8852aprobe phy [--phy-stop-after reset|bb|txpwr|bbreset|rfa]\n";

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

void append_failure(std::string& failure, const std::string& text) {
    if (!failure.empty()) failure += "; ";
    failure += text;
}

int run_fw(const std::filesystem::path& firmware_directory, const rtw89::ax::Logger& log) {
    Rtw89Proxy proxy;
    rtw89::ax::EarlyState state;
    std::unique_ptr<rtw89::ax::Rtw8852aDma> dma;
    std::string error;
    std::string failure;
    bool operation_ok = false;
    bool power_attempted = false;

    if (!open_rtl8852ae(proxy, log, error)) {
        log("rtw8852a: " + error);
        proxy.close();
        log("RESULT failed: " + error);
        return 1;
    }
    if (!rtw89::ax::read_chip_ver(proxy, state, error, log)) {
        failure = "chip version: " + error;
    } else {
        dma = std::make_unique<rtw89::ax::Rtw8852aDma>(proxy);
        power_attempted = true;
        if (!rtw89::ax::power_on(proxy, state, error, log)) {
            failure = "power_on: " + error;
        } else {
            if (!dma->init(state.cv, error, log)) {
                failure = "DMA init: " + error;
            } else if (!dma->load_and_start(firmware_directory, error, log)) {
                failure = "firmware download/start: " + error;
            } else {
                operation_ok = true;
            }
        }
    }

    if (!operation_ok && dma) {
        log("rtw8852a: firmware path failed; capturing register snapshot before cleanup");
        log(dma->describe_status());
    }

    // Cleanup runs for success and failure alike.  DMA is stopped while the
    // card is still powered, then the WCPU/eFuse power-off sequence runs, and
    // finally the proxy handle is closed (close ops remain armed if stop failed).
    if (dma) {
        std::string dma_error;
        if (!dma->stop(dma_error, log)) {
            log("rtw8852a: DMA stop failed: " + dma_error);
            if (operation_ok) failure.clear();
            append_failure(failure, "DMA stop: " + dma_error);
            operation_ok = false;
        }
    }
    if (power_attempted) {
        std::string power_error;
        if (!rtw89::ax::power_off(proxy, state, power_error, log)) {
            log("rtw8852a: power_off failed: " + power_error);
            if (operation_ok) failure.clear();
            append_failure(failure, "power_off: " + power_error);
            operation_ok = false;
        } else {
            log("rtw8852a: power_off complete");
        }
    }
    proxy.close();

    if (!operation_ok) {
        if (failure.empty()) failure = "unknown firmware probe failure";
        log("RESULT failed: " + failure);
        return 1;
    }
    log("RESULT ok: reached fw");
    return 0;
}

int run_mac(const std::filesystem::path& firmware_directory, const rtw89::ax::Logger& log) {
    Rtw89Proxy proxy;
    rtw89::ax::EarlyState state;
    std::unique_ptr<rtw89::ax::Rtw8852aDma> dma;
    std::unique_ptr<rtw89::ax::Rtw8852aMac> mac;
    std::string error;
    std::string failure;
    bool operation_ok = false;
    bool power_attempted = false;

    if (!open_rtl8852ae(proxy, log, error)) {
        log("rtw8852a: " + error);
        proxy.close();
        log("RESULT failed: " + error);
        return 1;
    }
    if (!rtw89::ax::read_chip_ver(proxy, state, error, log)) {
        failure = "chip version: " + error;
    } else {
        dma = std::make_unique<rtw89::ax::Rtw8852aDma>(proxy);
        power_attempted = true;
        if (!rtw89::ax::power_on(proxy, state, error, log)) {
            failure = "power_on: " + error;
        } else if (!dma->init(state.cv, error, log)) {
            failure = "DMA init: " + error;
        } else if (!dma->load_and_start(firmware_directory, error, log)) {
            failure = "firmware download/start: " + error;
        } else {
            mac = std::make_unique<rtw89::ax::Rtw8852aMac>(proxy, *dma, state.cv);
            log("rtw8852a: starting AX MAC initialization after firmware ready");
            if (!mac->init(error, log)) {
                failure = "MAC init: " + error;
            } else if (!mac->send_default_tables(error, log)) {
                failure = "MAC readiness default tables: " + error;
            } else {
                operation_ok = true;
                log("rtw8852a: AX MAC post-firmware init and H2C/ACK checks complete");
            }
        }
    }

    if (!operation_ok) {
        if (dma) {
            log("rtw8852a: mac path failed; capturing DMA/HAXI register snapshot before cleanup");
            log(dma->describe_status());
        }
        if (mac) {
            log("rtw8852a: mac path failed; capturing AX MAC register snapshot before cleanup");
            log(mac->describe_status());
        }
    }

    // Same failure-safe teardown as fw: stop DMA while powered, power the
    // MAC/WCPU off, then close the proxy (replay remains armed if stop failed).
    if (dma) {
        std::string dma_error;
        if (!dma->stop(dma_error, log)) {
            log("rtw8852a: DMA stop failed: " + dma_error);
            if (operation_ok) failure.clear();
            append_failure(failure, "DMA stop: " + dma_error);
            operation_ok = false;
        }
    }
    if (power_attempted) {
        std::string power_error;
        if (!rtw89::ax::power_off(proxy, state, power_error, log)) {
            log("rtw8852a: power_off failed: " + power_error);
            if (operation_ok) failure.clear();
            append_failure(failure, "power_off: " + power_error);
            operation_ok = false;
        } else {
            log("rtw8852a: power_off complete");
        }
    }
    proxy.close();

    if (!operation_ok) {
        if (failure.empty()) failure = "unknown AX MAC probe failure";
        log("RESULT failed: " + failure);
        return 1;
    }
    log("RESULT ok: reached mac");
    return 0;
}

int run_phy(const std::filesystem::path& firmware_directory, const rtw89::ax::Logger& log,
            rtw89::ax::PhyStopAfter stop_after) {
    Rtw89Proxy proxy;
    rtw89::ax::EarlyState state;
    std::unique_ptr<rtw89::ax::Rtw8852aDma> dma;
    std::unique_ptr<rtw89::ax::Rtw8852aMac> mac;
    std::unique_ptr<rtw89::ax::Rtw8852aPhy> phy;
    std::string error;
    std::string failure;
    bool operation_ok = false;
    bool power_attempted = false;

    if (!open_rtl8852ae(proxy, log, error)) {
        log("rtw8852a: " + error);
        proxy.close();
        log("RESULT failed: " + error);
        return 1;
    }
    if (!rtw89::ax::read_chip_ver(proxy, state, error, log)) {
        failure = "chip version: " + error;
    } else {
        dma = std::make_unique<rtw89::ax::Rtw8852aDma>(proxy);
        power_attempted = true;
        if (!rtw89::ax::power_on(proxy, state, error, log)) {
            failure = "power_on: " + error;
        } else if (!rtw89::ax::read_efuse(proxy, state, error, log)) {
            failure = "eFuse/phycap for PHY: " + error;
        } else {
            // Read trims once, then give the firmware/DMA stage the same fresh
            // power-on state as Linux's probe-then-start sequence.  The decoded
            // state.phycap_fields/state.efuse remain available to PHY.
            log("rtw8852a: PHY: eFuse/phycap populated; power-cycling before DMA/firmware");
            std::string cycle_error;
            if (!rtw89::ax::power_off(proxy, state, cycle_error, log)) {
                failure = "power cycle after eFuse: " + cycle_error;
            } else if (!rtw89::ax::power_on(proxy, state, error, log)) {
                failure = "power_on after eFuse: " + error;
            } else if (!dma->init(state.cv, error, log)) {
                failure = "DMA init: " + error;
            } else if (!dma->load_and_start(firmware_directory, error, log)) {
                failure = "firmware download/start: " + error;
            } else {
                mac = std::make_unique<rtw89::ax::Rtw8852aMac>(proxy, *dma, state.cv);
                log("rtw8852a: starting AX MAC initialization after firmware ready");
                if (!mac->init(error, log)) {
                    failure = "MAC init: " + error;
                } else if (!mac->send_default_tables(error, log)) {
                    failure = "MAC readiness default tables: " + error;
                } else {
                    rtw89::FirmwareImage image;
                    std::string detail;
                    const auto selected = rtw89::select_firmware_for_cv(
                        firmware_directory, state.cv, image, &detail,
                        rtw89::FirmwareFamily::Rtw8852a);
                    if (selected != rtw89::FirmwareError::None) {
                        failure = "PHY firmware ELM select: " +
                                  (detail.empty()
                                       ? std::string(rtw89::firmware_error_string(selected))
                                       : detail);
                    } else {
                        // MAC consumed generic H2C seq0 (set_ofld) and seq1
                        // (default CMAC); RF pages continue at seq2.
                        phy = std::make_unique<rtw89::ax::Rtw8852aPhy>(
                            proxy, *dma, state.cv, state.phycap_fields, 2);
                        log("rtw8852a: starting AX PHY initialization (RFE=" +
                            hex4(state.efuse.rfe_type) + " CV=" +
                            std::to_string(static_cast<unsigned>(state.cv)) + ")");
                        if (!phy->init(image, state.efuse.rfe_type, error, log, stop_after)) {
                            failure = "PHY init: " + error;
                        } else {
                            operation_ok = true;
                            if (stop_after == rtw89::ax::PhyStopAfter::None) {
                                log("rtw8852a: AX PHY init sequence complete; RFK/channel/DM remain for next milestone");
                            } else {
                                log("rtw8852a: AX PHY bisect prefix complete; cleanup follows");
                            }
                        }
                    }
                }
            }
        }
    }

    if (!operation_ok) {
        if (dma) {
            log("rtw8852a: phy path failed; capturing DMA/HAXI register snapshot before cleanup");
            log(dma->describe_status());
        }
        if (mac) {
            log("rtw8852a: phy path failed; capturing AX MAC register snapshot before cleanup");
            log(mac->describe_status());
        }
        if (phy) {
            log("rtw8852a: phy path failed; capturing AX PHY register snapshot before cleanup");
            log(phy->describe_status());
        }
    }

    if (dma) {
        std::string dma_error;
        if (!dma->stop(dma_error, log)) {
            log("rtw8852a: DMA stop failed: " + dma_error);
            if (operation_ok) failure.clear();
            append_failure(failure, "DMA stop: " + dma_error);
            operation_ok = false;
        }
    }
    if (power_attempted) {
        std::string power_error;
        if (!rtw89::ax::power_off(proxy, state, power_error, log)) {
            log("rtw8852a: power_off failed: " + power_error);
            if (operation_ok) failure.clear();
            append_failure(failure, "power_off: " + power_error);
            operation_ok = false;
        } else {
            log("rtw8852a: power_off complete");
        }
    }
    proxy.close();

    if (!operation_ok) {
        if (failure.empty()) failure = "unknown AX PHY probe failure";
        log("RESULT failed: " + failure);
        return 1;
    }
    log("RESULT ok: reached phy");
    return 0;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    enum class Command { None, Id, Efuse, Fw, Mac, Phy };
    Command command = Command::None;
    bool log_set = false;
    bool fw_dir_set = false;
    bool phy_stop_after_set = false;
    std::filesystem::path log_path;
    std::filesystem::path fw_dir = L"third_party/linux-firmware-rtw8922a";
    rtw89::ax::PhyStopAfter phy_stop_after = rtw89::ax::PhyStopAfter::None;
    for (int i = 1; i < argc; ++i) {
        const std::wstring_view arg(argv[i]);
        if (arg == L"--log") {
            if (log_set || ++i == argc) {
                std::fputs(kUsage, stderr);
                return 2;
            }
            log_path = argv[i];
            log_set = true;
        } else if (arg == L"--fw-dir") {
            if (fw_dir_set || ++i == argc) {
                std::fputs(kUsage, stderr);
                return 2;
            }
            fw_dir = argv[i];
            fw_dir_set = true;
        } else if (arg == L"--phy-stop-after") {
            if (phy_stop_after_set || ++i == argc) {
                std::fputs(kUsage, stderr);
                return 2;
            }
            const std::wstring_view stage(argv[i]);
            if (stage == L"reset") phy_stop_after = rtw89::ax::PhyStopAfter::ResetBbRf;
            else if (stage == L"bb") phy_stop_after = rtw89::ax::PhyStopAfter::BbTable;
            else if (stage == L"txpwr") phy_stop_after = rtw89::ax::PhyStopAfter::TxpwrUnit;
            else if (stage == L"bbreset") phy_stop_after = rtw89::ax::PhyStopAfter::BbReset;
            else if (stage == L"rfa") phy_stop_after = rtw89::ax::PhyStopAfter::RfPathA;
            else {
                std::fputs(kUsage, stderr);
                return 2;
            }
            phy_stop_after_set = true;
        } else if (arg == L"id" && command == Command::None) {
            command = Command::Id;
        } else if (arg == L"efuse" && command == Command::None) {
            command = Command::Efuse;
        } else if (arg == L"fw" && command == Command::None) {
            command = Command::Fw;
        } else if (arg == L"mac" && command == Command::None) {
            command = Command::Mac;
        } else if (arg == L"phy" && command == Command::None) {
            command = Command::Phy;
        } else {
            std::fputs(kUsage, stderr);
            return 2;
        }
    }
    if (command == Command::None ||
        (fw_dir_set && command != Command::Fw && command != Command::Mac &&
         command != Command::Phy) ||
        (phy_stop_after_set && command != Command::Phy)) {
        std::fputs(kUsage, stderr);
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

    if (command == Command::Id) return run_id(log);
    if (command == Command::Efuse) return run_efuse(log);
    if (command == Command::Fw) return run_fw(fw_dir, log);
    if (command == Command::Mac) return run_mac(fw_dir, log);
    return run_phy(fw_dir, log, phy_stop_after);
}
