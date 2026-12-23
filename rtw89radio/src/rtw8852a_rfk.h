// SPDX-License-Identifier: GPL-2.0-only
// RTL8852A (RTW89_CHIP_AX, 10EC:8852) host-side RFK calibration.
//
// Partial port of Linux drivers/net/wireless/realtek/rtw89/rtw8852a_rfk.c from
// the pinned snapshot research/linux-8852a/linux/ (torvalds/linux commit
// 204d9a62039b78714199e4e77b03d07618af1f3e).  RTL8852A has no firmware RFK:
// the host driver directly programs RF (0xc000/0xd000 windows, 20-bit RMW +
// 1 us) and BB (logical address + AX cr_base 0x10000) registers.
//
// Implemented, line-by-line against the snapshot:
//   rtw8852a_rfk_init    = rtw8852a_rck -> rtw8852a_dack -> rtw8852a_rx_dck(true)
//                          (rtw8852a.c:1486-1494, ops at rtw8852a.c:2295-2308)
//     * RCK  : _rck                    rtw8852a_rfk.c:1550-1591
//     * DACK : _dac_cal/_afe_init/_addck*/_dack*/_dack_reload*/_check_*
//              rtw8852a_rfk.c:164-551, wrapper at :3622-3632
//     * RXDCK: _set_rx_dck/_rx_dck/_wait_rx_mode
//              rtw8852a_rfk.c:1674-1778, wrapper at :3655-3675
//   rtw8852a_rfk_channel = the first step of the Linux channel sequence,
//                          rtw8852a_rx_dck(phy0, is_afe=true)
//                          (rtw8852a.c:1496-1512).  The following Linux steps
//                          (rtw8852a_iqk, rtw8852a_tssi, rtw8852a_dpk) are NOT
//                          ported here and are skipped with a logged notice.
//
// Not ported (and not silently faked): IQK, TSSI (incl. tssi_scan / track /
// wifi_scan_notify), DPK (incl. dpk_track).  Their reg5 tables ARE included in
// rtw8852a_rfk_tables.inc (all 74 upstream tables) so a later port can use
// them directly through the same parser.
//
// BTC coex notifications (rtw89_btc_ntfy_wl_rfk / rtw89_btc_phymap /
// rtw89_btc_ntfy_preserve_bt_time / rtw89_btc_ntfy_conn_rfk) and the MAC
// scheduler pause (rtw89_chip_stop_sch_tx / resume_sch_tx) have no counterpart
// in this codebase; they are intentional no-ops at the exact upstream call
// sites (see the comments in rtw8852a_rfk.cpp).
//
// ---------------------------------------------------------------------------
// How to call (rtw89aprobe / integration)
// ---------------------------------------------------------------------------
// Every step is a plain RF/BB register sequence over the already-initialized
// Rtw8852aPhy RF helpers and the existing RegProxy; no DMA/H2C queue is used,
// so RFK must run after Rtw8852aPhy::init() has loaded BB/RF/NCTL tables and
// the RF power state is enabled:
//
//   // once, after phy->init(...success...) and before/after set_channel():
//   std::string rfk_error;
//   if (!rtw89::ax::rtw8852a_rfk_init(*phy, proxy, log, rfk_error)) { ... }
//   // after every phy->set_channel(channel, width, ...) on channel change:
//   if (!rtw89::ax::rtw8852a_rfk_channel(*phy, proxy, log, rfk_error)) { ... }
//
// Linux order is: rfk_init inside rtw89_phy_dm_init (after bb_sethw/NCTL and
// before set_channel), and rfk_channel after the RF/BB channel tune
// (rtw89_chip_set_channel -> rtw89_set_channel and set_channel_done).
// For this bring-up tree: call rtw8852a_rfk_init() once after phy->init() and
// call rtw8852a_rfk_channel() right after each successful phy->set_channel().
// RX calibration leaves RF mode in RX (RF 0x00 MOD=3) and restores the saved
// RSV1 / DCK fine tune, so it is safe to run with monitor RX armed.
//
// proxy is used directly for BB reads/writes; the logical Linux rtw89_phy_*
// addresses are converted here with +0x10000 (AX phy_def.cr_base, phy.c:9438),
// exactly like rtw8852a_phy.cpp.  No BE register or HWSI/ADSEL path is used.
// RF accesses go through Rtw8852aPhy::read_rf_register/write_rf_register, which
// already add cr_base and the required 1 us post-write delay.
//
// `Logger` is rtw89::ax::Logger (std::function<void(const std::string&)>);
// pass {} to stay silent.  Logs are prefixed "rtw8852a-rfk: ".
//
// Error / timeout policy (revised after the first real-card run)
// --------------------------------------------------------------
// Bus errors (failed proxy/RF read/write) abort immediately and return false
// with a stage/register/value description.  Calibration polls (RCK, ADDCK,
// MSBK, DADCK, wait_rx_mode) keep Linux's read_poll_timeout_atomic structure
// (read first, then delay_us, then timeout_us from the first read), but the
// TIMEOUTS are widened for user-mode RegProxy/IOCTL latency: Linux's atomic
// bus gives RCK 20 us and ADDCK/MSBK/DADCK/wait_rx_mode 5-10 ms, which is far
// below one Windows MMIO round trip.  The first real-card run showed RCK's
// done bit (RF 0x1c BIT(3)) already set in the very next register read after
// the poll had "timed out", and the RCK result was written back before the
// hardware calibration finished.  Timeouts now are: RCK 50 ms, ADDCK 100 ms,
// MSBK/DADCK 100 ms per poll, wait_rx_mode 50 ms (delay_us arguments stay
// upstream's 2/1/2 us).  In addition, a completion observed by a confirming
// re-read after the deadline is accepted as success (the bit may have landed
// while the final read was in flight).
//
// On a genuine poll timeout the remaining upstream steps are still executed,
// the timeout is logged ("TIMEOUT: ...") and counted in stats().  By default
// fail_on_timeout is FALSE (bring-up): timeouts are reported as warnings in
// the log and init()/channel() still return true so the probe can reach
// set_channel()/TX and report diagnostics.  Set options.fail_on_timeout=true
// for strict mode, where the call returns false with the timeout list.
// Per-stage results are always available in stats() and describe_status().
//
// State: DACK measurements live in this object (Rtw8852aRfk).  The convenience
// free functions create a fresh object per call; the Linux flow has no cross-
// call dependency on DACK state (dack_done/dack_cnt are informational), so
// both styles behave identically.  Use the class if you want to keep stats().
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include "rtw8852a_early.h" // rtw89::ax::Logger (std::function<void(const std::string&)>)

class RegProxy;

namespace rtw89::ax {

class Rtw8852aPhy;

// struct rtw89_reg5_def (core.h:5353-5359) / enum rtw89_rfk_flag (phy.h:923-930).
enum Rtw8852aRfkFlag : std::uint8_t {
  kWrf = 0,   // rtw89_write_rf(path, addr, mask, data)
  kWm = 1,    // rtw89_phy_write32_mask(addr, mask, data)  data = unshifted field value
  kWs = 2,    // rtw89_phy_write32_set(addr, mask)
  kWc = 3,    // rtw89_phy_write32_clr(addr, mask)
  kDelay = 4, // udelay(data) microseconds
};

struct Rtw8852aRfkDef {
  Rtw8852aRfkFlag flag;
  std::uint8_t path;
  std::uint32_t addr;
  std::uint32_t mask;
  std::uint32_t data;
};
static_assert(sizeof(Rtw8852aRfkDef) == 16, "rtw89_reg5_def-compatible layout (u8,u8,pad,u32 x3)");

struct Rtw8852aRfkTable {
  const char* name;
  const Rtw8852aRfkDef* defs;
  std::uint32_t size;
};

// All 74 tables from rtw8852a_rfk_table.c (1232 defs), in upstream order.
// Backed by generated rtw8852a_rfk_tables.inc.
[[nodiscard]] std::span<const Rtw8852aRfkTable> rtw8852a_rfk_tables();
[[nodiscard]] const Rtw8852aRfkTable* rtw8852a_rfk_find_table(std::string_view name);

// struct rtw89_dack_info (core.h:6766-6779), same array shapes.
struct Rtw8852aRfkDackInfo {
  static constexpr std::size_t kPaths = 2;
  static constexpr std::size_t kIdx = 2;
  static constexpr std::size_t kMsbk = 16;
  bool dack_done = false;
  std::uint8_t msbk_d[kPaths][kIdx][kMsbk]{};
  std::uint8_t dadck_d[kPaths][kIdx]{};
  std::uint16_t addck_d[kPaths][kIdx]{};
  std::uint16_t biask_d[kPaths][kIdx]{};
  std::uint32_t dack_cnt = 0;
  bool addck_timeout[kPaths]{};
  bool dadck_timeout[kPaths]{};
  bool msbk_timeout[kPaths]{};
};

// Extra diagnostics for bring-up (not part of Linux's structs).
struct Rtw8852aRfkStats {
  std::uint32_t bb_reads = 0;
  std::uint32_t bb_writes = 0;
  std::uint32_t rf_reads = 0;
  std::uint32_t rf_writes = 0;
  std::uint32_t table_executions = 0;
  std::uint32_t table_defs = 0;
  std::uint64_t delay_us = 0; // explicit delays issued (tables + fsleep/udelay)
  std::uint32_t poll_timeouts = 0;
  bool rck_done = false;
  bool rck_timeout[2]{};
  Rtw8852aRfkDackInfo dack;
  std::uint32_t rx_dck_runs = 0;
  std::uint32_t rx_dck_wait_rx_timeouts = 0;
  bool channel_rx_dck_done = false;
  std::uint32_t channel_calls = 0;
};

struct Rtw8852aRfkOptions {
  bool init_rck = true;
  bool init_dack = true;
  bool init_rx_dck = true;
  bool channel_rx_dck = true;
  // true: poll timeouts make init()/channel() return false (after running the
  // remaining Linux steps).  false (default, bring-up): timeouts are only
  // logged as warnings and recorded in stats(); the call still returns true.
  bool fail_on_timeout = false;
};

// Stateful RFK runner for one Rtw8852aPhy + RegProxy pair.  Not thread-safe;
// call it from the same control path that runs PHY init / set_channel.
class Rtw8852aRfk {
 public:
  Rtw8852aRfk(Rtw8852aPhy& phy, RegProxy& proxy, Logger log = {});
  ~Rtw8852aRfk();
  Rtw8852aRfk(const Rtw8852aRfk&) = delete;
  Rtw8852aRfk& operator=(const Rtw8852aRfk&) = delete;

  void set_options(const Rtw8852aRfkOptions& options);
  [[nodiscard]] const Rtw8852aRfkOptions& options() const;

  // rtw8852a_rfk_init: RCK (both paths) -> DACK (_dac_cal) -> RX_DCK(AFE).
  bool init(std::string& error);
  // rtw8852a_rfk_channel: RX_DCK(AFE) only (IQK/TSSI/DPK not ported).
  bool channel(std::string& error);

  [[nodiscard]] const Rtw8852aRfkStats& stats() const;
  [[nodiscard]] std::string describe_status() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Convenience entry points requested by the integration contract.
bool rtw8852a_rfk_init(Rtw8852aPhy& phy, RegProxy& proxy, const Logger& log,
                       std::string& error);
bool rtw8852a_rfk_channel(Rtw8852aPhy& phy, RegProxy& proxy, const Logger& log,
                          std::string& error);

// Offline selftest (no hardware): verifies the generated table set (74 tables,
// 1232 defs, flag histogram, masks/data alignment, key per-table counts and a
// few spot values), the register constants used by the ported functions and
// the table lookup helper.  Returns false and fills error on the first failure.
[[nodiscard]] bool rtw8852a_rfk_selftest(std::string& error);

} // namespace rtw89::ax
