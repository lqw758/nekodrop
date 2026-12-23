// SPDX-License-Identifier: GPL-2.0-only
// RTL8852AE minimal host-side coex/PTA bring-up.
// Direct MAC/RF subset of Linux rtw89_btc_ntfy_init ->
// rtw8852a_btc_set_rfe + rtw8852a_btc_init_cfg (rtw89_mac_coex_init).
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

class Rtw89Proxy;

namespace rtw89::ax {

using Rtw8852aCoexLog = std::function<void(const std::string&)>;

// rtw89_phy_write_rf-like callback: path 0=A,1=B; 8-bit RF address; aligned
// 20-bit mask and unshifted field value.  Usually wraps
// Rtw8852aPhy::write_rf_register.
using Rtw8852aCoexRfWrite = std::function<bool(
    std::uint8_t path, std::uint32_t address, std::uint32_t mask,
    std::uint32_t data, std::string& error)>;

struct Rtw8852aCoexStatus {
  std::uint32_t btc_func_en = 0;       // 0xDA20
  std::uint32_t gpio_muxcfg = 0;       // 0x0040 (includes byte 0x0041)
  std::uint32_t csr_mode = 0;          // 0xDA40
  std::uint32_t wl_pri_msk = 0;        // 0xDA10
  std::uint32_t btc_break_table = 0;   // 0xDA2C
  std::uint32_t bt_coex_msk_table = 0; // 0xDA30
  std::uint32_t bt_coex_cfg_2 = 0;     // 0xDA34
  std::uint32_t tdma_mode = 0;         // 0xDA4C
  std::uint32_t bt_coex_cfg_5 = 0;     // 0xDA6C
  std::uint32_t cca_cfg_0 = 0;         // 0xC340 low 16 bits
  std::uint32_t trxptcl_resp_0 = 0;    // 0xCC04
  bool pta_wl_tx_en = false;           // BTC_FUNC_EN bit1
  bool enbt = false;                   // GPIO_MUXCFG bit5
  bool rtk_bt_enable = false;          // TDMA_MODE bit0
  bool btcca_enabled = false;          // CCA_CFG_0 bit5
  bool btcca_brk_txop_disabled = false; // CCA_CFG_0 bit9 == 0
  bool rsp_chk_btcca_disabled = false; // TRXPTCL_RESP_0 bit25 == 0
  bool csr_bt_stats_enabled = false;   // CSR_MODE bits{16,3,2} all set
  bool wl_tx_resp_hi = false;          // BT_COEX_MSK_TABLE bit3
  bool wl_beacon_hi = false;           // WL_PRI_MSK bit8
  bool break_table_set = false;        // ==0xf0ffffff
};

// Linux rtw89_btc_ntfy_poweron only updates driver counters, no MMIO.  Capture
// and log the pre-init hardware evidence at this exact staging point.
[[nodiscard]] Rtw8852aCoexStatus rtw8852a_coex_read_status(Rtw89Proxy& proxy);
void rtw8852a_coex_log_status(Rtw89Proxy& proxy, std::string_view context,
                              const Rtw8852aCoexLog& log);

void rtw8852a_coex_poweron(Rtw89Proxy& proxy, const Rtw8852aCoexLog& log = {});

// rtw89_btc_ntfy_init(BTC_MODE_NORMAL) deterministic hardware subset:
// rtw8852a_btc_set_rfe(rfe_type) then rtw8852a_btc_init_cfg = PTA init,
// WL-TX-response/BEACON priority, RF WLSEL/TRX mask table, break table and
// BT counters.  Host BTC firmware bookkeeping/H2C messages are NOT included.
[[nodiscard]] bool rtw8852a_coex_init(Rtw89Proxy& proxy, std::uint8_t rfe_type,
                                      const Rtw8852aCoexRfWrite& rf_write,
                                      std::string& error,
                                      const Rtw8852aCoexLog& log = {});

} // namespace rtw89::ax
