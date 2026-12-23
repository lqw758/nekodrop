// SPDX-License-Identifier: GPL-2.0-only
// RTL8852A host-side RFK: RCK + DACK + RX DCK.
//
// Ported line-by-line from the pinned Linux rtw89 snapshot
// research/linux-8852a/linux/rtw8852a_rfk.c (torvalds/linux commit
// 204d9a62039b78714199e4e77b03d07618af1f3e).  Upstream function names are kept
// in the comments next to each method so every block can be diffed directly.
// Register constants and the reg5 tables are generated from the same snapshot
// into rtw8852a_rfk_tables.inc (see the header of that file).
//
// No kernel framework is used here:
//   * rtw89_phy_read32 / write32(_set/_clr/_mask)  -> bb_read/write_field/set/clr
//     on RegProxy with the AX cr_base 0x10000 added (phy.c:9438).
//   * rtw89_read_rf / write_rf                     -> Rtw8852aPhy helpers
//     (direct 0xc000/0xd000 windows, 20-bit, 1 us post-write delay inside PHY).
//   * rtw89_rfk_parser                             -> parse_table() below.
//   * read_poll_timeout_atomic                     -> poll_loop() below, same
//     immediate-first-read / delay_us / timeout_us semantics.
//   * udelay(n) / fsleep(n)                        -> delay_us(n) (busy wait).
//   * BTC coex notifications and scheduler pause    -> no-op, marked NO-OP.
#include "rtw8852a_rfk.h"

#include "rtw8852a_phy.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace rtw89::ax {
namespace rfk {
// Generated inside rtw89::ax::rfk: namespace reg { R_*/B_*/RR_* constants } and
// kT_rtw8852a_* table objects + kAllRfkTables.
#include "rtw8852a_rfk_tables.inc"
} // namespace rfk

namespace {

using namespace rfk;     // kT_* tables
using namespace rfk::reg; // R_*/B_*/RR_* constants (generated from reg.h)

constexpr std::uint32_t kPhyCrBase = 0x10000u; // rtw89_phy_gen_ax.cr_base (phy.c:9438)
constexpr std::uint32_t kRfRegMask = 0x000FFFFFu; // RFREG_MASK (core.h:48)
constexpr std::uint32_t kMaskDword = 0xFFFFFFFFu; // MASKDWORD (core.h:47)
constexpr std::uint8_t kPathA = 0;
constexpr std::uint8_t kPathB = 1;
constexpr std::uint8_t kRfPathMax = 2;
// enum rtw89_rf_path_bit: RF_A = BIT(0), RF_B = BIT(1), RF_AB = RF_A | RF_B.
// _kpath() returns RF_AB because 8852A is single-PHY here (dbcc_en = false).
constexpr std::uint32_t kRfAb = 0x3u;
constexpr std::size_t kDackMsbkNr = 16; // RTW89_DACK_MSBK_NR (core.h:6768)
constexpr std::size_t kAddcTavg = 100;  // ADDC_T_AVG (rtw8852a_rfk.c:354)
// Linux errno ETIMEDOUT, only used for the upstream-style "ret = %d" log lines.
constexpr int kETimedOut = -110;

// Poll timeouts.  Linux's read_poll_timeout_atomic values assume an atomic
// MMIO read costing ~1 us: RCK 20 us (delay 2), ADDCK/MSBK/DADCK 10000 us
// (delay 1), wait_rx_mode 5000 us (delay 2).  A user-mode RegProxy/IOCTL round
// trip on Windows is tens to hundreds of microseconds, so 20 us expires after
// the very first read; the first real-card run showed RF 0x1c.BIT(3) set in
// the next read right after the "timeout".  Keep the upstream delay_us values
// and widen only the timeout budgets to give the hardware hundreds of retries.
constexpr std::uint32_t kRckPollTimeoutUs = 50000;        // Linux: 20 us
constexpr std::uint32_t kAddckPollTimeoutUs = 100000;     // Linux: 10000 us
constexpr std::uint32_t kDackPollTimeoutUs = 100000;      // Linux: 10000 us
constexpr std::uint32_t kWaitRxPollTimeoutUs = 50000;     // Linux: 5000 us

std::string hex32(std::uint32_t value) {
  char text[11]{};
  std::snprintf(text, sizeof(text), "0x%08x", static_cast<unsigned>(value));
  return text;
}

std::string hex20(std::uint32_t value) {
  char text[8]{};
  std::snprintf(text, sizeof(text), "0x%05x", static_cast<unsigned>(value & kRfRegMask));
  return text;
}

// FIELD_GET_SIGNED(mask, reg): extract a (non-contiguous-free) field and sign
// extend from the field's top bit.  Only used by _check_addc's debug averages.
std::int32_t field_get_signed(std::uint32_t mask, std::uint32_t reg) {
  const unsigned shift = static_cast<unsigned>(std::countr_zero(mask));
  const unsigned width = static_cast<unsigned>(std::popcount(mask));
  const std::uint32_t value = (reg & mask) >> shift;
  const std::uint32_t sign_bit = 1u << (width - 1u);
  return static_cast<std::int32_t>((value ^ sign_bit) - sign_bit);
}

} // namespace

// ---------------------------------------------------------------------------
// Rtw8852aRfk::Impl
// ---------------------------------------------------------------------------
struct Rtw8852aRfk::Impl {
  Impl(Rtw8852aPhy& phy_, RegProxy& proxy_, Logger log_)
      : phy(phy_), proxy(proxy_), log(std::move(log_)) {}

  Rtw8852aPhy& phy;
  RegProxy& proxy;
  Logger log;
  Rtw8852aRfkOptions options;
  Rtw8852aRfkStats stats;
  // rtwdev->is_tssi_mode[]: rtw8852a_rfk_init() clears both before RCK
  // (rtw8852a.c:1488-1489).  Only _rx_dck consults it here; TSSI is not
  // ported, so it stays false.  Kept for line-by-line fidelity.
  bool is_tssi_mode[kRfPathMax] = {false, false};
  // Timeout descriptions collected during one init()/channel() call.
  std::vector<std::string> timeouts;
  // Last poll_loop() diagnostics, appended to timeout log lines.
  std::uint32_t last_poll_attempts = 0;
  std::uint32_t last_poll_last_value = 0;
  std::uint32_t last_poll_timeout_us = 0;

  // ---- logging -----------------------------------------------------------
  void log_msg(const std::string& text) const {
    if (log) log("rtw8852a-rfk: " + text);
  }
  void note_timeout(const std::string& what) {
    ++stats.poll_timeouts;
    char diag[96]{};
    std::snprintf(diag, sizeof(diag), " [poll attempts=%u, last=0x%x, budget=%u us]",
                  static_cast<unsigned>(last_poll_attempts),
                  static_cast<unsigned>(last_poll_last_value),
                  static_cast<unsigned>(last_poll_timeout_us));
    const std::string full = what + diag;
    timeouts.push_back(full);
    if (log) log("rtw8852a-rfk: TIMEOUT: " + full);
  }
  std::string timeout_summary() const {
    std::string joined;
    for (const auto& t : timeouts) {
      if (!joined.empty()) joined += "; ";
      joined += t;
    }
    return joined;
  }
  bool finish_timeouts(const char* stage, std::string& error) {
    if (timeouts.empty()) return true;
    if (!options.fail_on_timeout) {
      log_msg(std::string("WARNING: ") + stage + ": " + std::to_string(timeouts.size()) +
              " calibration poll timeout(s) ignored (fail_on_timeout=false): " +
              timeout_summary());
      return true;
    }
    error = std::string(stage) + ": " + std::to_string(timeouts.size()) +
            " calibration poll timeout(s): " + timeout_summary();
    return false;
  }

  // ---- delays ------------------------------------------------------------
  void delay_us(std::uint32_t us) {
    stats.delay_us += us;
    // Linux udelay(): busy wait.  fsleep(600) is 600 MICROseconds as well.
    const auto start = std::chrono::steady_clock::now();
    const auto deadline = start + std::chrono::microseconds(us);
    while (std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
  }

  // ---- BB access (logical rtw89_phy_* address, cr_base added here) -------
  // rtw89_read32(rtwdev, addr + cr_base) / rtw89_phy_read32_mask (phy.h:798-806).
  bool bb_read(std::uint32_t logical, std::uint32_t& value, std::string& error) {
    const std::uint32_t physical = logical + kPhyCrBase;
    const std::uint32_t raw = proxy.read32(physical);
    ++stats.bb_reads;
    if (proxy.failed() || raw == 0xFFFFFFFFu || raw == 0xEAEAEAEAu) {
      error = "BB read logical=" + hex32(logical) + " physical=" + hex32(physical) +
              " returned " + hex32(raw) +
              (proxy.failed() ? " [RegProxy failed]" : " [dead-bus value]");
      return false;
    }
    value = raw;
    return true;
  }
  // rtw89_read32_mask: returns the field shifted down to bit 0.
  bool bb_read_field(std::uint32_t logical, std::uint32_t mask, std::uint32_t& field,
                     std::string& error) {
    if (mask == 0) {
      error = "BB read mask is zero at logical=" + hex32(logical);
      return false;
    }
    std::uint32_t raw = 0;
    if (!bb_read(logical, raw, error)) return false;
    field = (raw & mask) >> std::countr_zero(mask);
    return true;
  }
  // rtw89_raw_write32 / rtw89_phy_write32 (full 32-bit write).
  bool bb_write(std::uint32_t logical, std::uint32_t value, std::string& error) {
    const std::uint32_t physical = logical + kPhyCrBase;
    ++stats.bb_writes;
    if (!proxy.write32(physical, value) || proxy.failed()) {
      error = "BB write logical=" + hex32(logical) + " physical=" + hex32(physical) +
              " value=" + hex32(value) + " failed";
      return false;
    }
    return true;
  }
  // rtw89_write32_mask: data is an unshifted field value; shift by ctz(mask),
  // then (orig & ~mask) | ((data << shift) & mask).  See core.h:8476-8500.
  bool bb_write_field(std::uint32_t logical, std::uint32_t mask, std::uint32_t data,
                      std::string& error) {
    if (mask == 0) {
      error = "BB write mask is zero at logical=" + hex32(logical);
      return false;
    }
    std::uint32_t orig = 0;
    if (!bb_read(logical, orig, error)) return false;
    const unsigned shift = static_cast<unsigned>(std::countr_zero(mask));
    const std::uint32_t updated = (orig & ~mask) | ((data << shift) & mask);
    return bb_write(logical, updated, error);
  }
  // rtw89_write32_set: orig | bits.
  bool bb_set(std::uint32_t logical, std::uint32_t bits, std::string& error) {
    std::uint32_t orig = 0;
    if (!bb_read(logical, orig, error)) return false;
    return bb_write(logical, orig | bits, error);
  }
  // rtw89_write32_clr: orig & ~bits.
  bool bb_clr(std::uint32_t logical, std::uint32_t bits, std::string& error) {
    std::uint32_t orig = 0;
    if (!bb_read(logical, orig, error)) return false;
    return bb_write(logical, orig & ~bits, error);
  }

  // ---- RF access (Rtw8852aPhy direct AX windows, 20-bit, 1 us inside) ----
  // rtw89_read_rf(path, addr, mask): returns the field shifted down to bit 0.
  bool rf_read(std::uint8_t path, std::uint32_t addr, std::uint32_t mask,
               std::uint32_t& field, std::string& error) {
    if (mask == 0 || (mask & ~kRfRegMask) != 0) {
      error = "RF read invalid mask " + hex32(mask) + " at path=" + std::to_string(path) +
              " addr=" + hex20(addr);
      return false;
    }
    std::uint32_t raw = 0;
    std::string detail;
    if (!phy.read_rf_register(path, addr & 0xFFu, raw, detail)) {
      error = "RF read path=" + std::string(path == kPathA ? "A" : "B") + " addr=" +
              hex20(addr) + " mask=" + hex32(mask) + " failed: " + detail;
      return false;
    }
    ++stats.rf_reads;
    field = (raw & mask) >> std::countr_zero(mask);
    return true;
  }
  // rtw89_write_rf(path, addr, mask, data): data is unshifted; PHY does
  // (old & ~mask) | ((data << ctz(mask)) & mask), full 20-bit wire value, then
  // udelay(1).
  bool rf_write(std::uint8_t path, std::uint32_t addr, std::uint32_t mask,
                std::uint32_t data, std::string& error) {
    if (mask == 0 || (mask & ~kRfRegMask) != 0) {
      error = "RF write invalid mask " + hex32(mask) + " at path=" + std::to_string(path) +
              " addr=" + hex20(addr);
      return false;
    }
    std::string detail;
    if (!phy.write_rf_register(path, addr & 0xFFu, mask, data, detail)) {
      error = "RF write path=" + std::string(path == kPathA ? "A" : "B") + " addr=" +
              hex20(addr) + " mask=" + hex32(mask) + " data=" + hex32(data) + " failed: " +
              detail;
      return false;
    }
    ++stats.rf_writes;
    return true;
  }

  // ---- read_poll_timeout_atomic equivalent -------------------------------
  // Template matches include/linux/iopoll.h: read first (sleep_before_first =
  // false), succeed iff cond(value), otherwise if timeout_us elapsed since the
  // first read => -ETIMEDOUT, else delay_us and retry.  Bus errors abort.
  // Windows deviation: when the deadline is reached, perform one confirming
  // re-read before declaring a timeout, so a completion bit that landed while
  // the last (slow) IOCTL was in flight is accepted instead of being reported
  // as a timeout.
  template <typename ReadFn, typename CondFn>
  bool poll_loop(std::uint32_t delay_us_arg, std::uint32_t timeout_us, ReadFn&& read,
                 CondFn&& cond, bool& timed_out, std::string& /*error*/) {
    timed_out = false;
    last_poll_attempts = 0;
    last_poll_last_value = 0;
    last_poll_timeout_us = timeout_us;
    const auto start = std::chrono::steady_clock::now();
    for (;;) {
      std::uint32_t value = 0;
      if (!read(value)) return false;
      ++last_poll_attempts;
      last_poll_last_value = value;
      if (cond(value)) return true;
      if (std::chrono::steady_clock::now() - start >= std::chrono::microseconds(timeout_us)) {
        // Late-completion confirmation read (see comment above).
        if (!read(value)) return false;
        ++last_poll_attempts;
        last_poll_last_value = value;
        if (cond(value)) return true;
        timed_out = true;
        return true;
      }
      delay_us(delay_us_arg);
    }
  }
  bool poll_bb_field(std::uint32_t logical, std::uint32_t mask, std::uint32_t delay_us_arg,
                     std::uint32_t timeout_us, bool& timed_out, std::string& error) {
    return poll_loop(
        delay_us_arg, timeout_us,
        [&](std::uint32_t& value) { return bb_read_field(logical, mask, value, error); },
        [](std::uint32_t value) { return value != 0; }, timed_out, error);
  }
  bool poll_rf_field(std::uint8_t path, std::uint32_t addr, std::uint32_t mask,
                     std::uint32_t delay_us_arg, std::uint32_t timeout_us, bool& timed_out,
                     std::string& error) {
    return poll_loop(
        delay_us_arg, timeout_us,
        [&](std::uint32_t& value) { return rf_read(path, addr, mask, value, error); },
        [](std::uint32_t value) { return value != 0; }, timed_out, error);
  }

  // ---- rtw89_rfk_parser (phy.c:8848-8861) --------------------------------
  bool parse_table(const Rtw8852aRfkTable& table, std::string& error) {
    ++stats.table_executions;
    for (std::uint32_t i = 0; i < table.size; ++i) {
      const Rtw8852aRfkDef& def = table.defs[i];
      ++stats.table_defs;
      bool ok = true;
      switch (def.flag) {
        case kWrf:
          ok = rf_write(static_cast<std::uint8_t>(def.path), def.addr, def.mask, def.data,
                        error);
          break;
        case kWm:
          ok = bb_write_field(def.addr, def.mask, def.data, error);
          break;
        case kWs:
          ok = bb_set(def.addr, def.mask, error);
          break;
        case kWc:
          ok = bb_clr(def.addr, def.mask, error);
          break;
        case kDelay:
          delay_us(def.data);
          break;
        default:
          error = "RFK table " + std::string(table.name) + " entry " +
                  std::to_string(i) + " has unknown flag " +
                  std::to_string(static_cast<unsigned>(def.flag));
          return false;
      }
      if (!ok) {
        error = "RFK table " + std::string(table.name) + " entry " + std::to_string(i) +
                "/" + std::to_string(table.size) + " flag=" +
                std::to_string(static_cast<unsigned>(def.flag)) + " path=" +
                std::to_string(static_cast<unsigned>(def.path)) + " addr=" +
                hex32(def.addr) + " mask=" + hex32(def.mask) + " data=" + hex32(def.data) +
                " failed: " + error;
        return false;
      }
    }
    return true;
  }
  // rtw89_rfk_parser_by_cond(dev, cond, tbl_t, tbl_f).
  bool parse_table_cond(bool cond, const Rtw8852aRfkTable& when_true,
                        const Rtw8852aRfkTable& when_false, std::string& error) {
    return parse_table(cond ? when_true : when_false, error);
  }

  // =======================================================================
  // RCK: _rck (rtw8852a_rfk.c:1550-1591)
  // =======================================================================
  bool rck_path(std::uint8_t path, std::string& error) {
    log_msg("[RCK] ====== S" + std::to_string(path) + " RCK ======");
    std::uint32_t rf_reg5 = 0;
    // rtw89_read_rf(path, RR_RSV1, RFREG_MASK)
    if (!rf_read(path, RR_RSV1, kRfRegMask, rf_reg5, error)) return false;
    if (!rf_write(path, RR_RSV1, RR_RSV1_RST, 0x0, error)) return false;
    if (!rf_write(path, RR_MOD, RR_MOD_MASK, RR_MOD_V_RX, error)) return false;

    std::uint32_t mod_val = 0;
    if (!rf_read(path, RR_MOD, kRfRegMask, mod_val, error)) return false;
    log_msg("[RCK] RF0x00 = " + hex20(mod_val));

    // RCK trigger: RR_RCKC (0x1b) = 0x00240 full 20-bit write.
    if (!rf_write(path, RR_RCKC, kRfRegMask, 0x00240u, error)) return false;

    // read_poll_timeout_atomic(rtw89_read_rf, val, val, 2, 20, false,
    //                          rtwdev, path, 0x1c, BIT(3))
    bool timed_out = false;
    if (!poll_rf_field(path, 0x1c, 0x8u, 2, kRckPollTimeoutUs, timed_out, error)) return false;
    if (timed_out) {
      stats.rck_timeout[path] = true;
      note_timeout("[RCK] S" + std::to_string(path) + " timeout: RF 0x1c BIT(3) not set within " +
                   std::to_string(kRckPollTimeoutUs) + " us");
    }
    log_msg("[RCK] RCK ret = " + std::to_string(timed_out ? kETimedOut : 0));

    // rck_val = read_rf(path, RR_RCKC, RR_RCKC_CA); write_rf(path, RR_RCKC,
    // RFREG_MASK, rck_val)
    std::uint32_t rck_val = 0;
    if (!rf_read(path, RR_RCKC, RR_RCKC_CA, rck_val, error)) return false;
    if (!rf_write(path, RR_RCKC, kRfRegMask, rck_val, error)) return false;

    // RCK_ADC_OFFSET
    if (!rf_write(path, RR_RCKO, RR_RCKO_OFF, 0x4, error)) return false;
    if (!rf_write(path, RR_RFC, RR_RFC_CKEN, 0x1, error)) return false;
    if (!rf_write(path, RR_RFC, RR_RFC_CKEN, 0x0, error)) return false;
    if (!rf_write(path, RR_RSV1, kRfRegMask, rf_reg5, error)) return false;

    std::uint32_t c = 0, s = 0, o = 0;
    if (!rf_read(path, RR_RCKC, kRfRegMask, c, error)) return false;
    if (!rf_read(path, RR_RCKS, kRfRegMask, s, error)) return false;
    if (!rf_read(path, RR_RCKO, kRfRegMask, o, error)) return false;
    log_msg("[RCK] RF 0x1b / 0x1c / 0x1d = " + hex20(c) + " / " + hex20(s) + " / " + hex20(o));
    return true;
  }

  // rtw8852a_rck (rtw8852a_rfk.c:3622-3629): both paths, A then B.
  bool rck(std::string& error) {
    for (std::uint8_t path = 0; path < kRfPathMax; ++path) {
      if (!rck_path(path, error)) return false;
    }
    stats.rck_done = true;
    return true;
  }

  // =======================================================================
  // DACK (rtw8852a_rfk.c:164-551, wrapper :3631-3638)
  // =======================================================================
  // _afe_init (:164-167)
  bool afe_init(std::string& error) {
    return parse_table(kT_rtw8852a_rfk_afe_init_defs, error);
  }

  // _addck_backup (:169-185)
  bool addck_backup(std::string& error) {
    Rtw8852aRfkDackInfo& dack = stats.dack;
    if (!bb_clr(R_S0_RXDC2, B_S0_RXDC2_SEL, error)) return false;
    std::uint32_t v = 0;
    if (!bb_read_field(R_S0_ADDCK, B_S0_ADDCK_Q, v, error)) return false;
    dack.addck_d[0][0] = static_cast<std::uint16_t>(v);
    if (!bb_read_field(R_S0_ADDCK, B_S0_ADDCK_I, v, error)) return false;
    dack.addck_d[0][1] = static_cast<std::uint16_t>(v);

    if (!bb_clr(R_S1_RXDC2, B_S1_RXDC2_SEL, error)) return false;
    if (!bb_read_field(R_S1_ADDCK, B_S1_ADDCK_Q, v, error)) return false;
    dack.addck_d[1][0] = static_cast<std::uint16_t>(v);
    if (!bb_read_field(R_S1_ADDCK, B_S1_ADDCK_I, v, error)) return false;
    dack.addck_d[1][1] = static_cast<std::uint16_t>(v);
    return true;
  }

  // _addck_reload (:187-209)
  bool addck_reload(std::string& error) {
    const Rtw8852aRfkDackInfo& dack = stats.dack;
    if (!bb_write_field(R_S0_RXDC, B_S0_RXDC_I, dack.addck_d[0][0], error)) return false;
    if (!bb_write_field(R_S0_RXDC2, B_S0_RXDC2_Q2, (dack.addck_d[0][1] >> 6) & 0xFFFFu, error))
      return false;
    if (!bb_write_field(R_S0_RXDC, B_S0_RXDC_Q, (dack.addck_d[0][1] & 0x3Fu), error))
      return false;
    if (!bb_set(R_S0_RXDC2, B_S0_RXDC2_MEN, error)) return false;

    if (!bb_write_field(R_S1_RXDC, B_S1_RXDC_I, dack.addck_d[1][0], error)) return false;
    if (!bb_write_field(R_S1_RXDC2, B_S1_RXDC2_Q2, (dack.addck_d[1][1] >> 6) & 0xFFFFu, error))
      return false;
    if (!bb_write_field(R_S1_RXDC, B_S1_RXDC_Q, (dack.addck_d[1][1] & 0x3Fu), error))
      return false;
    if (!bb_set(R_S1_RXDC2, B_S1_RXDC2_EN, error)) return false;
    return true;
  }

  // _dack_backup_s0 (:211-246)
  bool dack_backup_s0(std::string& error) {
    Rtw8852aRfkDackInfo& dack = stats.dack;
    if (!bb_set(R_S0_DACKI, B_S0_DACKI_EN, error)) return false;
    if (!bb_set(R_S0_DACKQ, B_S0_DACKQ_EN, error)) return false;
    if (!bb_set(R_P0_NRBW, B_P0_NRBW_DBG, error)) return false;

    for (std::uint32_t i = 0; i < kDackMsbkNr; ++i) {
      std::uint32_t k = 0;
      if (!bb_write_field(R_S0_DACKI, B_S0_DACKI_AR, i, error)) return false;
      if (!bb_read_field(R_S0_DACKI7, B_S0_DACKI7_K, k, error)) return false;
      dack.msbk_d[0][0][i] = static_cast<std::uint8_t>(k);
      if (!bb_write_field(R_S0_DACKQ, B_S0_DACKQ_AR, i, error)) return false;
      if (!bb_read_field(R_S0_DACKQ7, B_S0_DACKQ7_K, k, error)) return false;
      dack.msbk_d[0][1][i] = static_cast<std::uint8_t>(k);
    }
    std::uint32_t k = 0;
    if (!bb_read_field(R_S0_DACKI2, B_S0_DACKI2_K, k, error)) return false;
    dack.biask_d[0][0] = static_cast<std::uint16_t>(k);
    if (!bb_read_field(R_S0_DACKQ2, B_S0_DACKQ2_K, k, error)) return false;
    dack.biask_d[0][1] = static_cast<std::uint16_t>(k);
    if (!bb_read_field(R_S0_DACKI8, B_S0_DACKI8_K, k, error)) return false;
    dack.dadck_d[0][0] = static_cast<std::uint8_t>(static_cast<std::uint8_t>(k) - 8);
    if (!bb_read_field(R_S0_DACKQ8, B_S0_DACKQ8_K, k, error)) return false;
    dack.dadck_d[0][1] = static_cast<std::uint8_t>(static_cast<std::uint8_t>(k) - 8);
    return true;
  }

  // _dack_backup_s1 (:248-282)
  bool dack_backup_s1(std::string& error) {
    Rtw8852aRfkDackInfo& dack = stats.dack;
    if (!bb_set(R_S1_DACKI, B_S1_DACKI_EN, error)) return false;
    if (!bb_set(R_S1_DACKQ, B_S1_DACKQ_EN, error)) return false;
    if (!bb_set(R_P1_DBGMOD, B_P1_DBGMOD_ON, error)) return false;

    for (std::uint32_t i = 0; i < kDackMsbkNr; ++i) {
      std::uint32_t k = 0;
      if (!bb_write_field(R_S1_DACKI, B_S1_DACKI_AR, i, error)) return false;
      if (!bb_read_field(R_S1_DACKI7, B_S1_DACKI_K, k, error)) return false;
      dack.msbk_d[1][0][i] = static_cast<std::uint8_t>(k);
      if (!bb_write_field(R_S1_DACKQ, B_S1_DACKQ_AR, i, error)) return false;
      if (!bb_read_field(R_S1_DACKQ7, B_S1_DACKQ7_K, k, error)) return false;
      dack.msbk_d[1][1][i] = static_cast<std::uint8_t>(k);
    }
    std::uint32_t k = 0;
    if (!bb_read_field(R_S1_DACKI2, B_S1_DACKI2_K, k, error)) return false;
    dack.biask_d[1][0] = static_cast<std::uint16_t>(k);
    if (!bb_read_field(R_S1_DACKQ2, B_S1_DACKQ2_K, k, error)) return false;
    dack.biask_d[1][1] = static_cast<std::uint16_t>(k);
    if (!bb_read_field(R_S1_DACKI8, B_S1_DACKI8_K, k, error)) return false;
    dack.dadck_d[1][0] = static_cast<std::uint8_t>(static_cast<std::uint8_t>(k) - 8);
    if (!bb_read_field(R_S1_DACKQ8, B_S1_DACKQ8_K, k, error)) return false;
    dack.dadck_d[1][1] = static_cast<std::uint8_t>(static_cast<std::uint8_t>(k) - 8);
    return true;
  }

  // _dack_reload_by_path (:284-342)
  bool dack_reload_by_path(std::uint8_t path, std::uint8_t index, std::string& error) {
    const Rtw8852aRfkDackInfo& dack = stats.dack;
    const std::uint32_t idx_offset = index == 0 ? 0u : 0x50u;
    const std::uint32_t path_offset = path == kPathA ? 0u : 0x2000u;
    const std::uint32_t tmp_offset = idx_offset + path_offset;

    // msbk_d: 15/14/13/12 -> 0x5e14, then 11..8 -> 0x5e18, 7..4 -> 0x5e1c,
    // 3..0 -> 0x5e20; one byte per msbk entry.
    for (std::uint32_t group = 0; group < 4; ++group) {
      std::uint32_t tmp = 0;
      // (i + 12), (i + 8), (i + 4), (i + 0) for i = 0..3
      for (std::uint32_t i = 0; i < kDackMsbkNr / 4; ++i) {
        tmp |= static_cast<std::uint32_t>(dack.msbk_d[path][index][i + (3 - group) * 4])
               << (i * 8);
      }
      const std::uint32_t tmp_reg = 0x5E14u + group * 4u + tmp_offset;
      if (!bb_write(tmp_reg, tmp, error)) return false;
      // rtw89_debug("[DACK]0x%x=0x%x", tmp_reg, read32_mask(tmp_reg, MASKDWORD))
      std::uint32_t readback = 0;
      if (!bb_read_field(tmp_reg, kMaskDword, readback, error)) return false;
      log_msg("[DACK]0x" + hex32(tmp_reg).substr(2) + "=" + hex32(readback));
    }
    // dadak_d/biask_d: (biask << 22) | (dadck << 14) at 0x5e24.
    const std::uint32_t tmp = (static_cast<std::uint32_t>(dack.biask_d[path][index]) << 22) |
                              (static_cast<std::uint32_t>(dack.dadck_d[path][index]) << 14);
    return bb_write(0x5E24u + tmp_offset, tmp, error);
  }

  // _dack_reload (:344-352)
  bool dack_reload(std::uint8_t path, std::string& error) {
    for (std::uint8_t i = 0; i < 2; ++i) {
      if (!dack_reload_by_path(path, i, error)) return false;
    }
    return parse_table_cond(path == kPathA, kT_rtw8852a_rfk_dack_reload_defs_a,
                            kT_rtw8852a_rfk_dack_reload_defs_b, error);
  }

  // _check_addc (:355-380)
  bool check_addc(std::uint8_t path, std::string& error) {
    if (!parse_table_cond(path == kPathA, kT_rtw8852a_rfk_check_addc_defs_a,
                          kT_rtw8852a_rfk_check_addc_defs_b, error))
      return false;
    std::int32_t dc_re = 0, dc_im = 0;
    for (std::size_t i = 0; i < kAddcTavg; ++i) {
      std::uint32_t tmp = 0;
      if (!bb_read_field(R_DBG32_D, kMaskDword, tmp, error)) return false;
      dc_re += field_get_signed(0xFFF000u, tmp);
      dc_im += field_get_signed(0x000FFFu, tmp);
    }
    dc_re /= static_cast<std::int32_t>(kAddcTavg);
    dc_im /= static_cast<std::int32_t>(kAddcTavg);
    char buf[128]{};
    std::snprintf(buf, sizeof(buf), "[DACK]S%u,dc_re = 0x%x,dc_im =0x%x",
                  static_cast<unsigned>(path), static_cast<unsigned>(dc_re),
                  static_cast<unsigned>(dc_im));
    log_msg(buf);
    return true;
  }

  // _addck (:382-419)
  bool addck(std::string& error) {
    bool timed_out = false;
    // S0
    if (!parse_table(kT_rtw8852a_rfk_addck_reset_defs_a, error)) return false;
    log_msg("[DACK]before S0 ADDCK");
    if (!check_addc(kPathA, error)) return false;
    if (!parse_table(kT_rtw8852a_rfk_addck_trigger_defs_a, error)) return false;
    // read_poll_timeout_atomic(rtw89_phy_read32_mask, val, val, 1, 10000, false,
    //                          rtwdev, 0x1e00, BIT(0))
    if (!poll_bb_field(0x1E00u, 0x1u, 1, kAddckPollTimeoutUs, timed_out, error)) return false;
    if (timed_out) {
      stats.dack.addck_timeout[0] = true;
      note_timeout("[DACK]S0 ADDCK timeout: BB 0x1e00 BIT(0) not set within " +
                   std::to_string(kAddckPollTimeoutUs) + " us");
    }
    log_msg("[DACK]ADDCK ret = " + std::to_string(timed_out ? kETimedOut : 0));
    log_msg("[DACK]after S0 ADDCK");
    if (!check_addc(kPathA, error)) return false;
    if (!parse_table(kT_rtw8852a_rfk_addck_restore_defs_a, error)) return false;

    // S1
    if (!parse_table(kT_rtw8852a_rfk_addck_reset_defs_b, error)) return false;
    log_msg("[DACK]before S1 ADDCK");
    if (!check_addc(kPathB, error)) return false;
    if (!parse_table(kT_rtw8852a_rfk_addck_trigger_defs_b, error)) return false;
    if (!poll_bb_field(0x3E00u, 0x1u, 1, kAddckPollTimeoutUs, timed_out, error)) return false;
    if (timed_out) {
      stats.dack.addck_timeout[1] = true;
      note_timeout("[DACK]S1 ADDCK timeout: BB 0x3e00 BIT(0) not set within " +
                   std::to_string(kAddckPollTimeoutUs) + " us");
    }
    log_msg("[DACK]ADDCK ret = " + std::to_string(timed_out ? kETimedOut : 0));
    log_msg("[DACK]after S1 ADDCK");
    if (!check_addc(kPathB, error)) return false;
    if (!parse_table(kT_rtw8852a_rfk_addck_restore_defs_b, error)) return false;
    return true;
  }

  // _check_dadc (:421-434)
  bool check_dadc(std::uint8_t path, std::string& error) {
    if (!parse_table_cond(path == kPathA, kT_rtw8852a_rfk_check_dadc_defs_f_a,
                          kT_rtw8852a_rfk_check_dadc_defs_f_b, error))
      return false;
    if (!check_addc(path, error)) return false;
    return parse_table_cond(path == kPathA, kT_rtw8852a_rfk_check_dadc_defs_r_a,
                            kT_rtw8852a_rfk_check_dadc_defs_r_b, error);
  }

  // _dack_s0 (:436-482)
  bool dack_s0(std::string& error) {
    if (!parse_table(kT_rtw8852a_rfk_dack_defs_f_a, error)) return false;
    bool t1 = false, t2 = false;
    // read_poll_timeout_atomic(rtw89_phy_read32_mask, val, val, 1, 10000,
    //                          false, rtwdev, 0x5e28, BIT(15)) | ... 0x5e78 BIT(15)
    if (!poll_bb_field(0x5E28u, 0x8000u, 1, kDackPollTimeoutUs, t1, error)) return false;
    if (!poll_bb_field(0x5E78u, 0x8000u, 1, kDackPollTimeoutUs, t2, error)) return false;
    if (t1 || t2) {
      stats.dack.msbk_timeout[0] = true;
      note_timeout(std::string("[DACK]S0 MSBK timeout: BB 0x5e28 BIT(15) ") +
                   (t1 ? "timeout" : "ok") + ", BB 0x5e78 BIT(15) " +
                   (t2 ? "timeout" : "ok") + " (" + std::to_string(kDackPollTimeoutUs) +
                   " us each)");
    }
    log_msg("[DACK]DACK ret = " + std::to_string((t1 || t2) ? kETimedOut : 0));

    if (!parse_table(kT_rtw8852a_rfk_dack_defs_m_a, error)) return false;
    t1 = t2 = false;
    // ... 0x5e48 BIT(17) | ... 0x5e98 BIT(17)
    if (!poll_bb_field(0x5E48u, 0x20000u, 1, kDackPollTimeoutUs, t1, error)) return false;
    if (!poll_bb_field(0x5E98u, 0x20000u, 1, kDackPollTimeoutUs, t2, error)) return false;
    if (t1 || t2) {
      stats.dack.dadck_timeout[0] = true;
      note_timeout(std::string("[DACK]S0 DADACK timeout: BB 0x5e48 BIT(17) ") +
                   (t1 ? "timeout" : "ok") + ", BB 0x5e98 BIT(17) " +
                   (t2 ? "timeout" : "ok") + " (" + std::to_string(kDackPollTimeoutUs) +
                   " us each)");
    }
    log_msg("[DACK]DACK ret = " + std::to_string((t1 || t2) ? kETimedOut : 0));

    if (!parse_table(kT_rtw8852a_rfk_dack_defs_r_a, error)) return false;
    log_msg("[DACK]after S0 DADCK");
    if (!check_dadc(kPathA, error)) return false;
    if (!dack_backup_s0(error)) return false;
    if (!dack_reload(kPathA, error)) return false;
    return bb_clr(R_P0_NRBW, B_P0_NRBW_DBG, error);
  }

  // _dack_s1 (:484-530)
  bool dack_s1(std::string& error) {
    if (!parse_table(kT_rtw8852a_rfk_dack_defs_f_b, error)) return false;
    bool t1 = false, t2 = false;
    // ... 0x7e28 BIT(15) | ... 0x7e78 BIT(15)
    if (!poll_bb_field(0x7E28u, 0x8000u, 1, kDackPollTimeoutUs, t1, error)) return false;
    if (!poll_bb_field(0x7E78u, 0x8000u, 1, kDackPollTimeoutUs, t2, error)) return false;
    if (t1 || t2) {
      stats.dack.msbk_timeout[1] = true;
      note_timeout(std::string("[DACK]S1 MSBK timeout: BB 0x7e28 BIT(15) ") +
                   (t1 ? "timeout" : "ok") + ", BB 0x7e78 BIT(15) " +
                   (t2 ? "timeout" : "ok") + " (" + std::to_string(kDackPollTimeoutUs) +
                   " us each)");
    }
    log_msg("[DACK]DACK ret = " + std::to_string((t1 || t2) ? kETimedOut : 0));

    if (!parse_table(kT_rtw8852a_rfk_dack_defs_m_b, error)) return false;
    t1 = t2 = false;
    // ... 0x7e48 BIT(17) | ... 0x7e98 BIT(17)
    if (!poll_bb_field(0x7E48u, 0x20000u, 1, kDackPollTimeoutUs, t1, error)) return false;
    if (!poll_bb_field(0x7E98u, 0x20000u, 1, kDackPollTimeoutUs, t2, error)) return false;
    if (t1 || t2) {
      stats.dack.dadck_timeout[1] = true;
      note_timeout(std::string("[DACK]S1 DADACK timeout: BB 0x7e48 BIT(17) ") +
                   (t1 ? "timeout" : "ok") + ", BB 0x7e98 BIT(17) " +
                   (t2 ? "timeout" : "ok") + " (" + std::to_string(kDackPollTimeoutUs) +
                   " us each)");
    }
    log_msg("[DACK]DACK ret = " + std::to_string((t1 || t2) ? kETimedOut : 0));

    if (!parse_table(kT_rtw8852a_rfk_dack_defs_r_b, error)) return false;
    log_msg("[DACK]after S1 DADCK");
    if (!check_dadc(kPathB, error)) return false;
    if (!dack_backup_s1(error)) return false;
    if (!dack_reload(kPathB, error)) return false;
    return bb_clr(R_P1_DBGMOD, B_P1_DBGMOD_ON, error);
  }

  // _dack (:532-536): S0 then S1.
  bool dack(std::string& error) {
    if (!dack_s0(error)) return false;
    return dack_s1(error);
  }

  // _dack_dump (:110-162): upstream rtw89_debug output, condensed to one line
  // per path (addck/dadck/biask + the 16 msbk bytes for I and Q).
  void dack_dump() const {
    const Rtw8852aRfkDackInfo& dack = stats.dack;
    for (std::uint8_t path = 0; path < 2; ++path) {
      auto hexbytes = [&](const std::uint8_t* p) {
        std::string s;
        char b[4]{};
        for (std::size_t i = 0; i < kDackMsbkNr; ++i) {
          std::snprintf(b, sizeof(b), "%02x", static_cast<unsigned>(p[i]));
          s += b;
        }
        return s;
      };
      char buf[96]{};
      std::snprintf(buf, sizeof(buf), "[DACK]S%u ADC_DCK ic=0x%x qc=0x%x DAC_DCK ic=0x%x qc=0x%x",
                    static_cast<unsigned>(path), static_cast<unsigned>(dack.addck_d[path][0]),
                    static_cast<unsigned>(dack.addck_d[path][1]),
                    static_cast<unsigned>(dack.dadck_d[path][0]),
                    static_cast<unsigned>(dack.dadck_d[path][1]));
      std::string line = buf;
      std::snprintf(buf, sizeof(buf), " biask ic=0x%x qc=0x%x",
                    static_cast<unsigned>(dack.biask_d[path][0]),
                    static_cast<unsigned>(dack.biask_d[path][1]));
      line += buf;
      line += " MSBK ic=" + hexbytes(dack.msbk_d[path][0]) + " qc=" +
              hexbytes(dack.msbk_d[path][1]);
      log_msg(line);
    }
  }

  // _dac_cal (:490-548)
  bool dac_cal(std::string& error) {
    Rtw8852aRfkDackInfo& dack = stats.dack;
    dack.dack_done = false;
    log_msg("[DACK]DACK b");
    log_msg("[DACK]DACK start!!!");
    // rf0_0 = read_rf(A, RR_MOD, RFREG_MASK); rf1_0 = read_rf(B, RR_MOD, ...)
    std::uint32_t rf0_0 = 0, rf1_0 = 0;
    if (!rf_read(kPathA, RR_MOD, kRfRegMask, rf0_0, error)) return false;
    if (!rf_read(kPathB, RR_MOD, kRfRegMask, rf1_0, error)) return false;
    if (!afe_init(error)) return false;
    if (!rf_write(kPathA, RR_RSV1, RR_RSV1_RST, 0x0, error)) return false;
    if (!rf_write(kPathB, RR_RSV1, RR_RSV1_RST, 0x0, error)) return false;
    if (!rf_write(kPathA, RR_MOD, kRfRegMask, 0x30001u, error)) return false;
    if (!rf_write(kPathB, RR_MOD, kRfRegMask, 0x30001u, error)) return false;
    // NO-OP: rtw89_btc_ntfy_wl_rfk(phy0, RF_AB, BTC_WRFKT_DACK, BTC_WRFK_ONESHOT_START)
    if (!addck(error)) return false;
    // NO-OP: rtw89_btc_ntfy_wl_rfk(..., BTC_WRFKT_DACK, BTC_WRFK_ONESHOT_STOP)
    if (!addck_backup(error)) return false;
    if (!addck_reload(error)) return false;
    if (!rf_write(kPathA, RR_MOD, kRfRegMask, 0x40001u, error)) return false;
    if (!rf_write(kPathB, RR_MOD, kRfRegMask, 0x40001u, error)) return false;
    if (!rf_write(kPathA, RR_MODOPT, kRfRegMask, 0x0u, error)) return false;
    if (!rf_write(kPathB, RR_MODOPT, kRfRegMask, 0x0u, error)) return false;
    // NO-OP: rtw89_btc_ntfy_wl_rfk(..., BTC_WRFKT_DACK, BTC_WRFK_ONESHOT_START)
    if (!this->dack(error)) return false;
    // NO-OP: rtw89_btc_ntfy_wl_rfk(..., BTC_WRFKT_DACK, BTC_WRFK_ONESHOT_STOP)
    dack_dump();
    dack.dack_done = true;
    if (!rf_write(kPathA, RR_MOD, kRfRegMask, rf0_0, error)) return false;
    if (!rf_write(kPathB, RR_MOD, kRfRegMask, rf1_0, error)) return false;
    if (!rf_write(kPathA, RR_RSV1, RR_RSV1_RST, 0x1, error)) return false;
    if (!rf_write(kPathB, RR_RSV1, RR_RSV1_RST, 0x1, error)) return false;
    ++dack.dack_cnt;
    log_msg("[DACK]DACK finish!!!");
    return true;
  }

  // =======================================================================
  // RX DCK: _wait_rx_mode (:83-101), _set_rx_dck (:1674-1722), _rx_dck
  // (:1723-1778), rtw8852a_rx_dck (:3655-3675)
  // =======================================================================
  // _wait_rx_mode(rtwdev, _kpath(rtwdev, phy_idx)): for each path in kpath,
  // read_poll_timeout_atomic(rtw89_read_rf, rf_mode, rf_mode != 2, 2, 5000,
  //                          false, rtwdev, path, 0x00, RR_MOD_MASK)
  bool wait_rx_mode(std::uint8_t kpath, std::string& error) {
    for (std::uint8_t path = 0; path < kRfPathMax; ++path) {
      if (!(kpath & (1u << path))) continue;
      bool timed_out = false;
      if (!poll_loop(
              2, kWaitRxPollTimeoutUs,
              [&](std::uint32_t& value) {
                return rf_read(path, 0x00, RR_MOD_MASK, value, error);
              },
              [](std::uint32_t rf_mode) { return rf_mode != 2; }, timed_out, error))
        return false;
      if (timed_out) {
        ++stats.rx_dck_wait_rx_timeouts;
        note_timeout("[RFK] Wait S" + std::to_string(path) +
                     " to Rx mode timeout: RF 0x00 MOD stayed 2 for " +
                     std::to_string(kWaitRxPollTimeoutUs) + " us");
      }
      log_msg("[RFK] Wait S" + std::to_string(path) + " to Rx mode!! (ret = " +
              std::to_string(timed_out ? kETimedOut : 0) + ")");
    }
    return true;
  }

  // _set_rx_dck (:1674-1722)
  bool set_rx_dck(std::uint8_t path, bool is_afe, std::string& error) {
    log_msg("[RX_DCK] ==== S" + std::to_string(path) + " RX DCK (by " +
            (is_afe ? "AFE" : "RFC") + ")====");
    const std::uint32_t path_off = static_cast<std::uint32_t>(path) << 13;
    std::uint32_t ori_val = 0;
    // ori_val = rtw89_phy_read32_mask(rtwdev, R_P0_RXCK + (path << 13), MASKDWORD)
    if (!bb_read_field(R_P0_RXCK + path_off, kMaskDword, ori_val, error)) return false;

    if (is_afe) {
      if (!bb_set(R_P0_NRBW + path_off, B_P0_NRBW_DBG, error)) return false;
      if (!bb_set(R_P0_RXCK + path_off, B_P0_RXCK_ON, error)) return false;
      if (!bb_write_field(R_P0_RXCK + path_off, B_P0_RXCK_VAL, 0x3, error)) return false;
      if (!bb_set(R_S0_RXDC2 + path_off, B_S0_RXDC2_MEN, error)) return false;
      if (!bb_write_field(R_S0_RXDC2 + path_off, B_S0_RXDC2_AVG, 0x3, error)) return false;
      if (!bb_write_field(R_ANAPAR_PW15, B_ANAPAR_PW15_H, 0x3, error)) return false;
      if (!bb_clr(R_ANAPAR, B_ANAPAR_ADCCLK, error)) return false;
      if (!bb_clr(R_ANAPAR, B_ANAPAR_FLTRST, error)) return false;
      if (!bb_set(R_ANAPAR, B_ANAPAR_FLTRST, error)) return false;
      if (!bb_write_field(R_ANAPAR, B_ANAPAR_CRXBB, 0x1, error)) return false;
    }

    if (!rf_write(path, RR_DCK2, RR_DCK2_CYCLE, 0x3f, error)) return false;
    if (!rf_write(path, RR_DCK1, RR_DCK1_SEL, is_afe ? 0x1u : 0x0u, error)) return false;

    // NO-OP: rtw89_btc_ntfy_wl_rfk(phy_map, BTC_WRFKT_RXDCK, BTC_WRFK_ONESHOT_START)
    if (!rf_write(path, RR_DCK, RR_DCK_LV, 0x0, error)) return false;
    if (!rf_write(path, RR_DCK, RR_DCK_LV, 0x1, error)) return false;

    delay_us(600); // fsleep(600): 600 microseconds

    // NO-OP: rtw89_btc_ntfy_wl_rfk(phy_map, BTC_WRFKT_RXDCK, BTC_WRFK_ONESHOT_STOP)
    if (!rf_write(path, RR_DCK, RR_DCK_LV, 0x0, error)) return false;

    if (is_afe) {
      if (!bb_clr(R_P0_NRBW + path_off, B_P0_NRBW_DBG, error)) return false;
      // write32_mask(R_P0_RXCK + (path << 13), MASKDWORD, ori_val)
      if (!bb_write_field(R_P0_RXCK + path_off, kMaskDword, ori_val, error)) return false;
    }
    return true;
  }

  // _rx_dck (:1723-1778)
  bool rx_dck_core(bool is_afe, std::string& error) {
    log_msg("[RX_DCK] ****** RXDCK Start (Ver: 0xe) ******");
    const std::uint8_t kpath = kRfAb; // _kpath(phy0) with dbcc_en=false
    for (std::uint8_t path = 0; path < kRfPathMax; ++path) {
      if (!(kpath & (1u << path))) continue;
      std::uint32_t rf_reg5 = 0;
      if (!rf_read(path, RR_RSV1, kRfRegMask, rf_reg5, error)) return false;
      std::uint32_t dck_tune_raw = 0;
      // dck_tune = (u8)rtw89_read_rf(rtwdev, path, RR_DCK, RR_DCK_FINE)
      if (!rf_read(path, RR_DCK, RR_DCK_FINE, dck_tune_raw, error)) return false;
      const std::uint32_t dck_tune = dck_tune_raw & 0x1u;

      const std::uint32_t addr = 0x5818u + (static_cast<std::uint32_t>(path) << 13);
      if (is_tssi_mode[path]) {
        // TSSI pause: rtw89_phy_write32_set(rtwdev, addr, BIT(30))
        if (!bb_set(addr, 0x40000000u, error)) return false;
      }

      if (!rf_write(path, RR_RSV1, RR_RSV1_RST, 0x0, error)) return false;
      if (!rf_write(path, RR_DCK, RR_DCK_FINE, 0x0, error)) return false;
      if (!rf_write(path, RR_MOD, RR_MOD_MASK, RR_MOD_V_RX, error)) return false;
      if (!set_rx_dck(path, is_afe, error)) return false;
      if (!rf_write(path, RR_DCK, RR_DCK_FINE, dck_tune, error)) return false;
      if (!rf_write(path, RR_RSV1, kRfRegMask, rf_reg5, error)) return false;

      if (is_tssi_mode[path]) {
        // TSSI resume: rtw89_phy_write32_clr(rtwdev, addr, BIT(30))
        if (!bb_clr(addr, 0x40000000u, error)) return false;
      }
    }
    log_msg("[RX_DCK] RXDCK finish!!! (is_afe=" + std::string(is_afe ? "true" : "false") + ")");
    return true;
  }

  // rtw8852a_rx_dck (rtw8852a_rfk.c:3655-3675)
  bool rx_dck(bool is_afe, std::string& error) {
    ++stats.rx_dck_runs;
    // NO-OP: rtw89_btc_ntfy_wl_rfk(phy_map, BTC_WRFKT_RXDCK, BTC_WRFK_START)
    // NO-OP: rtw89_chip_stop_sch_tx(phy0, &tx_en, RTW89_SCH_TX_SEL_ALL)
    //        (no scheduler/TX queue in this codebase; the caller must not have
    //        a TX exchange in flight while calibrating)
    if (!wait_rx_mode(kRfAb, error)) return false;
    if (!rx_dck_core(is_afe, error)) return false;
    // NO-OP: rtw89_chip_resume_sch_tx(phy0, tx_en)
    // NO-OP: rtw89_btc_ntfy_wl_rfk(phy_map, BTC_WRFKT_RXDCK, BTC_WRFK_STOP)
    return true;
  }

  // ---- public stages ------------------------------------------------------
  bool run_init(std::string& error) {
    timeouts.clear();
    // rtw8852a_rfk_init (rtw8852a.c:1486-1494)
    is_tssi_mode[0] = false;
    is_tssi_mode[1] = false;
    if (options.init_rck) {
      if (!rck(error)) {
        error = "rtw8852a_rfk_init: rtw8852a_rck: " + error;
        log_msg("ERROR: " + error);
        return false;
      }
    } else {
      log_msg("init: rck skipped by option");
    }
    if (options.init_dack) {
      if (!dac_cal(error)) {
        error = "rtw8852a_rfk_init: rtw8852a_dack(_dac_cal): " + error;
        log_msg("ERROR: " + error);
        return false;
      }
    } else {
      log_msg("init: dack skipped by option");
    }
    if (options.init_rx_dck) {
      if (!rx_dck(true, error)) {
        error = "rtw8852a_rfk_init: rtw8852a_rx_dck(true): " + error;
        log_msg("ERROR: " + error);
        return false;
      }
    } else {
      log_msg("init: rx_dck skipped by option");
    }
    if (!finish_timeouts("rtw8852a_rfk_init", error)) {
      log_msg("ERROR: " + error);
      return false;
    }
    log_msg("init complete: rck=" + std::string(stats.rck_done ? "yes" : "no") +
            " dack=" + std::string(stats.dack.dack_done ? "yes" : "no") +
            " rx_dck_runs=" + std::to_string(stats.rx_dck_runs) +
            " poll_timeouts=" + std::to_string(stats.poll_timeouts) +
            " bb_rw=" + std::to_string(stats.bb_reads) + "/" + std::to_string(stats.bb_writes) +
            " rf_rw=" + std::to_string(stats.rf_reads) + "/" + std::to_string(stats.rf_writes));
    return true;
  }

  bool run_channel(std::string& error) {
    timeouts.clear();
    ++stats.channel_calls;
    // rtw8852a_rfk_channel (rtw8852a.c:1496-1512) is:
    //   rx_dck(phy0, true) -> iqk(phy0) -> tssi(phy0) -> dpk(phy0)
    // Only the first step is ported.  The rest are deliberately skipped (not
    // faked) and called out in the log.
    log_msg("channel: RX_DCK(AFE) only; rtw8852a_iqk/rtw8852a_tssi/rtw8852a_dpk "
            "are NOT implemented in this partial port");
    if (options.channel_rx_dck) {
      if (!rx_dck(true, error)) {
        error = "rtw8852a_rfk_channel: rtw8852a_rx_dck(true): " + error;
        log_msg("ERROR: " + error);
        return false;
      }
      stats.channel_rx_dck_done = true;
    } else {
      log_msg("channel: rx_dck skipped by option");
    }
    if (!finish_timeouts("rtw8852a_rfk_channel", error)) {
      log_msg("ERROR: " + error);
      return false;
    }
    log_msg("channel complete: rx_dck_runs=" + std::to_string(stats.rx_dck_runs) +
            " poll_timeouts=" + std::to_string(stats.poll_timeouts));
    return true;
  }
};

// ---------------------------------------------------------------------------
// Rtw8852aRfk public surface
// ---------------------------------------------------------------------------
Rtw8852aRfk::Rtw8852aRfk(Rtw8852aPhy& phy, RegProxy& proxy, Logger log)
    : impl_(std::make_unique<Impl>(phy, proxy, std::move(log))) {}
Rtw8852aRfk::~Rtw8852aRfk() = default;

void Rtw8852aRfk::set_options(const Rtw8852aRfkOptions& options) {
  impl_->options = options;
}
const Rtw8852aRfkOptions& Rtw8852aRfk::options() const { return impl_->options; }

bool Rtw8852aRfk::init(std::string& error) {
  error.clear();
  return impl_->run_init(error);
}
bool Rtw8852aRfk::channel(std::string& error) {
  error.clear();
  return impl_->run_channel(error);
}
const Rtw8852aRfkStats& Rtw8852aRfk::stats() const { return impl_->stats; }

std::string Rtw8852aRfk::describe_status() const {
  const Rtw8852aRfkStats& s = impl_->stats;
  const Rtw8852aRfkDackInfo& d = s.dack;
  std::string out;
  auto add = [&](const std::string& line) { out += line; out += '\n'; };
  add("rtw8852a-rfk: partial host RFK (RCK + DACK + RX DCK); IQK/TSSI/DPK/TSSI-scan not ported");
  add("  ops: bb_reads=" + std::to_string(s.bb_reads) + " bb_writes=" + std::to_string(s.bb_writes) +
      " rf_reads=" + std::to_string(s.rf_reads) + " rf_writes=" + std::to_string(s.rf_writes) +
      " table_runs=" + std::to_string(s.table_executions) + " table_defs=" +
      std::to_string(s.table_defs) + " delay_us=" + std::to_string(s.delay_us));
  add("  timeouts=" + std::to_string(s.poll_timeouts) + " rck_done=" + (s.rck_done ? "yes" : "no") +
      " rck_timeout A=" + (s.rck_timeout[0] ? "yes" : "no") + " B=" + (s.rck_timeout[1] ? "yes" : "no"));
  add("  dack_done=" + std::string(d.dack_done ? "yes" : "no") + " dack_cnt=" +
      std::to_string(d.dack_cnt) + " addck_timeout A=" + (d.addck_timeout[0] ? "yes" : "no") +
      " B=" + (d.addck_timeout[1] ? "yes" : "no") + " msbk_timeout A=" +
      (d.msbk_timeout[0] ? "yes" : "no") + " B=" + (d.msbk_timeout[1] ? "yes" : "no") +
      " dadck_timeout A=" + (d.dadck_timeout[0] ? "yes" : "no") + " B=" +
      (d.dadck_timeout[1] ? "yes" : "no"));
  for (int p = 0; p < 2; ++p) {
    char buf[160]{};
    std::snprintf(buf, sizeof(buf),
                  "  dack S%d: addck I=%u Q=%u dadck I=%u Q=%u biask I=%u Q=%u msbk I=%02x.. Q=%02x..",
                  p, static_cast<unsigned>(d.addck_d[p][0]), static_cast<unsigned>(d.addck_d[p][1]),
                  static_cast<unsigned>(d.dadck_d[p][0]), static_cast<unsigned>(d.dadck_d[p][1]),
                  static_cast<unsigned>(d.biask_d[p][0]), static_cast<unsigned>(d.biask_d[p][1]),
                  static_cast<unsigned>(d.msbk_d[p][0][0]), static_cast<unsigned>(d.msbk_d[p][1][0]));
    add(buf);
  }
  add("  rx_dck_runs=" + std::to_string(s.rx_dck_runs) + " wait_rx_timeouts=" +
      std::to_string(s.rx_dck_wait_rx_timeouts) + " channel_calls=" +
      std::to_string(s.channel_calls) + " channel_rx_dck_done=" +
      (s.channel_rx_dck_done ? "yes" : "no"));
  return out;
}

// ---------------------------------------------------------------------------
// Free functions
// ---------------------------------------------------------------------------
bool rtw8852a_rfk_init(Rtw8852aPhy& phy, RegProxy& proxy, const Logger& log,
                       std::string& error) {
  Rtw8852aRfk rfk(phy, proxy, log);
  return rfk.init(error);
}

bool rtw8852a_rfk_channel(Rtw8852aPhy& phy, RegProxy& proxy, const Logger& log,
                          std::string& error) {
  Rtw8852aRfk rfk(phy, proxy, log);
  return rfk.channel(error);
}

// ---------------------------------------------------------------------------
// Table access + offline selftest
// ---------------------------------------------------------------------------
std::span<const Rtw8852aRfkTable> rtw8852a_rfk_tables() {
  return std::span<const Rtw8852aRfkTable>(rfk::kAllRfkTables, rfk::kAllRfkTablesCount);
}

const Rtw8852aRfkTable* rtw8852a_rfk_find_table(std::string_view name) {
  for (const auto& table : rtw8852a_rfk_tables()) {
    if (table.name != nullptr && name == table.name) return &table;
  }
  return nullptr;
}

bool rtw8852a_rfk_selftest(std::string& error) {
  error.clear();
  auto fail = [&](const std::string& why) {
    error = "rtw8852a_rfk_selftest: " + why;
    return false;
  };
  const auto tables = rtw8852a_rfk_tables();
  std::uint32_t total = 0;
  std::uint32_t n_wrf = 0, n_wm = 0, n_ws = 0, n_wc = 0, n_delay = 0;
  for (std::size_t ti = 0; ti < tables.size(); ++ti) {
    const Rtw8852aRfkTable& t = tables[ti];
    if (t.name == nullptr || t.defs == nullptr || t.size == 0)
      return fail("table #" + std::to_string(ti) + " is empty");
    for (std::size_t tj = 0; tj < tables.size(); ++tj) {
      if (tj != ti && std::string_view(tables[tj].name) == t.name)
        return fail("duplicate table name " + std::string(t.name));
    }
    for (std::uint32_t i = 0; i < t.size; ++i) {
      const Rtw8852aRfkDef& d = t.defs[i];
      ++total;
      const std::string where = std::string(t.name) + "[" + std::to_string(i) + "]";
      switch (d.flag) {
        case kWrf: {
          ++n_wrf;
          if (d.path > 1) return fail(where + " WRF path out of range");
          if ((d.addr & ~0xFFu) != 0) return fail(where + " WRF addr is not 8-bit");
          if (d.mask == 0 || (d.mask & ~kRfRegMask) != 0)
            return fail(where + " WRF mask invalid");
          const unsigned shift = static_cast<unsigned>(std::countr_zero(d.mask));
          if (((d.data << shift) & ~d.mask) != 0) return fail(where + " WRF data outside mask");
          break;
        }
        case kWm: {
          ++n_wm;
          if ((d.addr & 3u) != 0) return fail(where + " WM addr unaligned");
          if (d.addr >= kPhyCrBase) return fail(where + " WM addr already has cr_base");
          if (d.mask == 0) return fail(where + " WM mask zero");
          const unsigned shift = static_cast<unsigned>(std::countr_zero(d.mask));
          if (((d.data << shift) & ~d.mask) != 0) return fail(where + " WM data outside mask");
          break;
        }
        case kWs:
        case kWc: {
          if (d.flag == kWs) ++n_ws; else ++n_wc;
          if ((d.addr & 3u) != 0) return fail(where + " WS/WC addr unaligned");
          if (d.addr >= kPhyCrBase) return fail(where + " WS/WC addr already has cr_base");
          if (d.mask == 0) return fail(where + " WS/WC mask zero");
          if (d.data != 0) return fail(where + " WS/WC carries data");
          break;
        }
        case kDelay: {
          ++n_delay;
          if (d.addr != 0 || d.mask != 0 || d.path != 0) return fail(where + " DELAY has stray fields");
          if (d.data == 0 || d.data > 1000) return fail(where + " DELAY out of range");
          break;
        }
        default:
          return fail(where + " unknown flag " + std::to_string(static_cast<unsigned>(d.flag)));
      }
    }
  }
  if (tables.size() != 74) return fail("expected 74 tables, got " + std::to_string(tables.size()));
  if (total != 1232) return fail("expected 1232 defs, got " + std::to_string(total));
  if (rfk::kAllRfkTablesCount != tables.size() || rfk::kAllRfkDefsCount != total)
    return fail("generated counters disagree with the table walk");
  if (n_wm != 1002 || n_ws != 116 || n_wc != 98 || n_wrf != 6 || n_delay != 10)
    return fail("flag histogram differs from upstream: WM=" + std::to_string(n_wm) +
                " WS=" + std::to_string(n_ws) + " WC=" + std::to_string(n_wc) +
                " WRF=" + std::to_string(n_wrf) + " DELAY=" + std::to_string(n_delay));

  // Per-table counts for every table used by RCK/DACK/RXDCK (and their order).
  struct Expect { const char* name; std::uint32_t size; };
  constexpr Expect kExpect[] = {
      {"rtw8852a_rfk_afe_init_defs", 8},
      {"rtw8852a_rfk_dack_reload_defs_a", 6},
      {"rtw8852a_rfk_dack_reload_defs_b", 6},
      {"rtw8852a_rfk_check_addc_defs_a", 6},
      {"rtw8852a_rfk_check_addc_defs_b", 6},
      {"rtw8852a_rfk_addck_reset_defs_a", 10},
      {"rtw8852a_rfk_addck_trigger_defs_a", 5},
      {"rtw8852a_rfk_addck_restore_defs_a", 5},
      {"rtw8852a_rfk_addck_reset_defs_b", 8},
      {"rtw8852a_rfk_addck_trigger_defs_b", 5},
      {"rtw8852a_rfk_addck_restore_defs_b", 5},
      {"rtw8852a_rfk_check_dadc_defs_f_a", 7},
      {"rtw8852a_rfk_check_dadc_defs_f_b", 7},
      {"rtw8852a_rfk_check_dadc_defs_r_a", 4},
      {"rtw8852a_rfk_check_dadc_defs_r_b", 4},
      {"rtw8852a_rfk_dack_defs_f_a", 20},
      {"rtw8852a_rfk_dack_defs_m_a", 4},
      {"rtw8852a_rfk_dack_defs_r_a", 5},
      {"rtw8852a_rfk_dack_defs_f_b", 20},
      {"rtw8852a_rfk_dack_defs_m_b", 4},
      {"rtw8852a_rfk_dack_defs_r_b", 5},
  };
  for (const auto& e : kExpect) {
    const Rtw8852aRfkTable* t = rtw8852a_rfk_find_table(e.name);
    if (t == nullptr) return fail(std::string("missing table ") + e.name);
    if (t->size != e.size)
      return fail(std::string(e.name) + " has " + std::to_string(t->size) + " defs, expected " +
                  std::to_string(e.size));
  }

  // Spot values from upstream (guards against a shifted parse).
  auto def_at = [&](const char* name, std::uint32_t i) -> const Rtw8852aRfkDef* {
    const Rtw8852aRfkTable* t = rtw8852a_rfk_find_table(name);
    return (t != nullptr && i < t->size) ? &t->defs[i] : nullptr;
  };
  {
    const Rtw8852aRfkDef* d = def_at("rtw8852a_rfk_afe_init_defs", 0);
    if (!d || d->flag != kWc || d->addr != 0x12EC || d->mask != 0x00008000u)
      return fail("afe_init_defs[0] mismatch (expect WC 0x12ec 0x8000)");
    d = def_at("rtw8852a_rfk_afe_init_defs", 1);
    if (!d || d->flag != kWs || d->addr != 0x12EC || d->mask != 0x00008000u)
      return fail("afe_init_defs[1] mismatch (expect WS 0x12ec 0x8000)");
    d = def_at("rtw8852a_rfk_dack_defs_f_a", 19);
    if (!d || d->flag != kDelay || d->data != 1)
      return fail("dack_defs_f_a[19] mismatch (expect DELAY 1)");
    d = def_at("rtw8852a_rfk_addck_trigger_defs_a", 3);
    if (!d || d->flag != kDelay || d->data != 1)
      return fail("addck_trigger_defs_a[3] mismatch (expect DELAY 1)");
    d = def_at("rtw8852a_rfk_check_dadc_defs_f_a", 6);
    if (!d || d->flag != kWrf || d->path != 0 || d->addr != 0x8F || d->mask != 0x02000u ||
        d->data != 1)
      return fail("check_dadc_defs_f_a[6] mismatch (expect WRF 0 0x8f 0x2000 1)");
    d = def_at("rtw8852a_rfk_dack_defs_r_b", 4);
    if (!d || d->flag != kWs || d->addr != 0x32A0 || d->mask != 0x00007000u)
      return fail("dack_defs_r_b[4] mismatch (expect WS 0x32a0 0x7000)");
  }

  // Register constants used by the ported functions (reg.h).
  using namespace rfk::reg;
  if (R_S0_RXDC2 != 0x12D8u || R_S1_RXDC2 != 0x32D8u || R_S0_ADDCK != 0x1E00u ||
      R_DBG32_D != 0x1730u || R_ANAPAR != 0x032Cu || R_P0_RXCK != 0x12A0u ||
      R_P0_NRBW != 0x12B8u || R_S0_DACKI != 0x5E00u || R_S1_DACKQ != 0x7E50u)
    return fail("BB register address constants disagree with reg.h");
  if (B_S0_RXDC2_SEL != 0x00000300u || B_S0_RXDC2_Q2 != 0x0000000Fu ||
      B_S0_RXDC2_MEN != 0x00000030u || B_S0_RXDC_I != 0x03FF0000u ||
      B_S0_RXDC_Q != 0xFC000000u || B_P0_RXCK_ON != 0x00080000u ||
      B_ANAPAR_ADCCLK != 0x40000000u || B_ANAPAR_FLTRST != 0x00400000u ||
      B_ANAPAR_CRXBB != 0x00070000u)
    return fail("BB field masks disagree with reg.h");
  if (RR_MOD != 0x00u || RR_MOD_MASK != 0x000F0000u || RR_MOD_V_RX != 0x3u ||
      RR_RSV1 != 0x05u || RR_RCKC != 0x1Bu || RR_RCKC_CA != 0x00007C00u ||
      RR_RCKO != 0x1Du || RR_RCKO_OFF != 0x00003E00u || RR_RFC != 0xF0u ||
      RR_RFC_CKEN != 0x2u || RR_DCK != 0x92u || RR_DCK_FINE != 0x2u ||
      RR_DCK_LV != 0x1u || RR_DCK1 != 0x93u || RR_DCK1_SEL != 0x8u ||
      RR_DCK2 != 0x94u || RR_DCK2_CYCLE != 0xFCu)
    return fail("RF constants disagree with reg.h");

  // Lookup helper must find the first and last upstream table.
  if (rtw8852a_rfk_find_table("rtw8852a_tssi_sys_defs") == nullptr ||
      rtw8852a_rfk_find_table("rtw8852a_rfk_iqk_restore_defs_dbcc_path1") == nullptr ||
      rtw8852a_rfk_find_table("no_such_table") != nullptr)
    return fail("table lookup helper failed");
  return true;
}

} // namespace rtw89::ax
