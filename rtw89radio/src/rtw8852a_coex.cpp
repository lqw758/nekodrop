// SPDX-License-Identifier: GPL-2.0-only
// Minimal deterministic MAC/RF subset of Linux RTL8852A coex startup.
// Snapshot: research/linux-8852a/linux/{mac.c rtw8852a.c coex.c reg.h}.
#include "rtw8852a_coex.h"

#include "rtw89_proxy.h"

#include <chrono>
#include <cstdio>
#include <sstream>
#include <thread>

namespace rtw89::ax {
namespace {
constexpr std::uint32_t kGpioMuxCfg = 0x0040;
constexpr std::uint32_t kCcaCfg0 = 0xC340;
constexpr std::uint32_t kTrxptclResp0 = 0xCC04;
constexpr std::uint32_t kRaxWlPriMsk = 0xDA10;
constexpr std::uint32_t kRaxBtcFuncEn = 0xDA20;
constexpr std::uint32_t kRtcBreakTable = 0xDA2C;
constexpr std::uint32_t kBtcBtCoexMskTable = 0xDA30;
constexpr std::uint32_t kRaxBtCoexCfg2 = 0xDA34;
constexpr std::uint32_t kRaxCsrMode = 0xDA40;
constexpr std::uint32_t kRaxTdmaMode = 0xDA4C;
constexpr std::uint32_t kRaxBtCoexCfg5 = 0xDA6C;
constexpr std::uint32_t kRaxLteCtrl = 0xDAF0;
constexpr std::uint32_t kRaxLteWdata = 0xDAF4;
constexpr std::uint32_t kRaxLteRdata = 0xDAF8;
constexpr std::uint32_t kRaxLteSwCfg2 = 0x003C;
constexpr std::uint32_t kBtcBreakParam = 0xf0ffffffu;

std::string hx(std::uint32_t v, int digits = 8) {
  char b[16]{};
  std::snprintf(b, sizeof(b), "%0*x", digits, v);
  return b;
}

bool fail(std::string& error, const std::string& what) {
  error = what;
  return false;
}
bool wr8(Rtw89Proxy& p, std::uint32_t a, std::uint8_t v, std::string& e, const char* what) {
  if (!p.write8(a, v) || p.failed()) return fail(e, std::string("COEX ") + what + " write8 @" + hx(a, 4) + " failed");
  return true;
}
bool wr16(Rtw89Proxy& p, std::uint32_t a, std::uint16_t v, std::string& e, const char* what) {
  if (!p.write16(a, v) || p.failed()) return fail(e, std::string("COEX ") + what + " write16 @" + hx(a, 4) + " failed");
  return true;
}
bool wr32(Rtw89Proxy& p, std::uint32_t a, std::uint32_t v, std::string& e, const char* what) {
  if (!p.write32(a, v) || p.failed()) return fail(e, std::string("COEX ") + what + " write32 @" + hx(a, 4) + " failed");
  return true;
}
bool rmw8(Rtw89Proxy& p, std::uint32_t a, std::uint8_t clear_bits, std::uint8_t set_bits,
          std::string& e, const char* what) {
  const auto old = p.read8(a);
  if (p.failed()) return fail(e, std::string("COEX ") + what + " read8 failed");
  return wr8(p, a, static_cast<std::uint8_t>((old & ~clear_bits) | set_bits), e, what);
}
bool rmw16(Rtw89Proxy& p, std::uint32_t a, std::uint16_t clear_bits, std::uint16_t set_bits,
           std::string& e, const char* what) {
  const auto old = p.read16(a);
  if (p.failed()) return fail(e, std::string("COEX ") + what + " read16 failed");
  return wr16(p, a, static_cast<std::uint16_t>((old & ~clear_bits) | set_bits), e, what);
}
bool rmw32(Rtw89Proxy& p, std::uint32_t a, std::uint32_t clear_bits, std::uint32_t set_bits,
           std::string& e, const char* what) {
  const auto old = p.read32(a);
  if (p.failed()) return fail(e, std::string("COEX ") + what + " read32 failed");
  return wr32(p, a, (old & ~clear_bits) | set_bits, e, what);
}

// Linux rtw89_mac_read/write_lte: poll R_AX_LTE_CTRL+3 bit5 (50us, timeout50ms),
// then indirect command/data registers.  A timeout is reported but, unlike the
// Linux early return, we continue the direct PTA programming and expose it.
bool wait_lte(Rtw89Proxy& p, std::string& e, bool& ready, const char* what) {
  using namespace std::chrono_literals;
  const auto deadline = std::chrono::steady_clock::now() + 50ms;
  do {
    if (p.read8(kRaxLteCtrl + 3) & 0x20u) {
      ready = !p.failed();
      return !p.failed() || fail(e, std::string("COEX ") + what + " LTE read failed");
    }
    if (p.failed()) return fail(e, std::string("COEX ") + what + " LTE poll failed");
    std::this_thread::sleep_for(1ms);
  } while (std::chrono::steady_clock::now() < deadline);
  ready = false;
  return true;
}

bool lte_read(Rtw89Proxy& p, std::uint32_t offset, std::uint32_t& value,
              std::string& e, bool& ready, const char* what) {
  if (!wait_lte(p, e, ready, what)) return false;
  if (!wr32(p, kRaxLteCtrl, 0x800f0000u | offset, e, what)) return false;
  value = p.read32(kRaxLteRdata);
  if (p.failed()) return fail(e, std::string("COEX ") + what + " LTE RDATA read failed");
  return true;
}
bool lte_write(Rtw89Proxy& p, std::uint32_t offset, std::uint32_t value,
               std::string& e, bool& ready, const char* what) {
  if (!wait_lte(p, e, ready, what)) return false;
  if (!wr32(p, kRaxLteWdata, value, e, what)) return false;
  return wr32(p, kRaxLteCtrl, 0xc00f0000u | offset, e, what);
}

// rtw8852a_set_trx_mask: RF LUT19-style indirect write sequence.
bool set_trx_mask(const Rtw8852aCoexRfWrite& rf, std::uint8_t path, std::uint32_t group,
                  std::uint32_t value, std::string& e, const char* what) {
  if (!rf(path, 0xef, 0xfffffu, 0x20000u, e)) return fail(e, std::string("COEX ") + what + " RR_LUTWE write failed: " + e);
  if (!rf(path, 0x33, 0xfffffu, group, e)) return fail(e, std::string("COEX ") + what + " RR_LUTWA write failed: " + e);
  if (!rf(path, 0x3f, 0xfffffu, value, e)) return fail(e, std::string("COEX ") + what + " RR_LUTWD0 write failed: " + e);
  if (!rf(path, 0xef, 0xfffffu, 0u, e)) return fail(e, std::string("COEX ") + what + " RR_LUTWE close failed: " + e);
  return true;
}
} // namespace

Rtw8852aCoexStatus rtw8852a_coex_read_status(Rtw89Proxy& p) {
  Rtw8852aCoexStatus s;
  s.btc_func_en = p.read32(kRaxBtcFuncEn);
  s.gpio_muxcfg = p.read32(kGpioMuxCfg);
  s.csr_mode = p.read32(kRaxCsrMode);
  s.wl_pri_msk = p.read32(kRaxWlPriMsk);
  s.btc_break_table = p.read32(kRtcBreakTable);
  s.bt_coex_msk_table = p.read32(kBtcBtCoexMskTable);
  s.bt_coex_cfg_2 = p.read32(kRaxBtCoexCfg2);
  s.tdma_mode = p.read32(kRaxTdmaMode);
  s.bt_coex_cfg_5 = p.read32(kRaxBtCoexCfg5);
  s.cca_cfg_0 = p.read16(kCcaCfg0);
  s.trxptcl_resp_0 = p.read32(kTrxptclResp0);
  s.pta_wl_tx_en = (s.btc_func_en & 0x2u) != 0;
  s.enbt = (s.gpio_muxcfg & 0x20u) != 0;
  s.rtk_bt_enable = (s.tdma_mode & 0x1u) != 0;
  s.btcca_enabled = (s.cca_cfg_0 & 0x20u) != 0;
  s.btcca_brk_txop_disabled = (s.cca_cfg_0 & 0x200u) == 0;
  s.rsp_chk_btcca_disabled = (s.trxptcl_resp_0 & (1u << 25)) == 0;
  s.csr_bt_stats_enabled = (s.csr_mode & ((1u << 16) | (1u << 3) | (1u << 2))) ==
                           ((1u << 16) | (1u << 3) | (1u << 2));
  s.wl_tx_resp_hi = (s.bt_coex_msk_table & (1u << 3)) != 0;
  s.wl_beacon_hi = (s.wl_pri_msk & (1u << 8)) != 0;
  s.break_table_set = s.btc_break_table == kBtcBreakParam;
  return s;
}

void rtw8852a_coex_log_status(Rtw89Proxy& proxy, std::string_view context,
                              const Rtw8852aCoexLog& log) {
  if (!log) return;
  const auto s = rtw8852a_coex_read_status(proxy);
  std::ostringstream out;
  out << "rtw8852a: COEX status[" << context << "] BTC_FUNC_EN[DA20]=" << hx(s.btc_func_en)
      << " PTA_WL_TX_EN(bit1)=" << (s.pta_wl_tx_en ? 1 : 0)
      << " GPIO_MUXCFG[0040]=" << hx(s.gpio_muxcfg) << " ENBT(bit5)=" << (s.enbt ? 1 : 0)
      << " mux_byte0=" << hx(s.gpio_muxcfg & 0xffu, 2) << " mux_byte1=" << hx((s.gpio_muxcfg >> 8) & 0xffu, 2)
      << " CSR_MODE[DA40]=" << hx(s.csr_mode) << " BT_STAT_EN=" << (s.csr_bt_stats_enabled ? 1 : 0)
      << " WL_PRI_MSK[DA10]=" << hx(s.wl_pri_msk) << " BCN_PRI(bit8)=" << (s.wl_beacon_hi ? 1 : 0)
      << " BREAK_TABLE[DA2C]=" << hx(s.btc_break_table) << " expected=" << hx(kBtcBreakParam)
      << " BT_COEX_MSK[DA30]=" << hx(s.bt_coex_msk_table) << " TX_RESP_PRI(bit3)=" << (s.wl_tx_resp_hi ? 1 : 0)
      << " BT_COEX_CFG2[DA34]=" << hx(s.bt_coex_cfg_2)
      << " TDMA[DA4C]=" << hx(s.tdma_mode) << " RTK_BT_EN=" << (s.rtk_bt_enable ? 1 : 0)
      << " COEX_CFG5[DA6C]=" << hx(s.bt_coex_cfg_5)
      << " CCA_CFG0[C340]=" << hx(s.cca_cfg_0, 4) << " BTCCA_EN=" << (s.btcca_enabled ? 1 : 0)
      << " BTCCA_BRK_TXOP_DIS=" << (s.btcca_brk_txop_disabled ? 1 : 0)
      << " TRXPTCL_RESP0[CC04]=" << hx(s.trxptcl_resp_0) << " RSP_CHK_BTCCA_DIS=" << (s.rsp_chk_btcca_disabled ? 1 : 0);
  log(out.str());
  if (proxy.failed()) log("rtw8852a: COEX status[" + std::string(context) + "] WARNING proxy reported MMIO failure");
}

void rtw8852a_coex_poweron(Rtw89Proxy& proxy, const Rtw8852aCoexLog& log) {
  // Exact Linux rtw89_btc_ntfy_poweron: only counters, zero hardware writes.
  if (log) {
    log("rtw8852a: COEX btc_ntfy_poweron(BTC_MODE_NORMAL staging): driver-counter notification only, no MMIO writes");
  }
  rtw8852a_coex_log_status(proxy, "post-MAC/pre-PHY baseline (before coex_init)", log);
}

bool rtw8852a_coex_init(Rtw89Proxy& proxy, std::uint8_t rfe_type,
                        const Rtw8852aCoexRfWrite& rf_write,
                        std::string& error, const Rtw8852aCoexLog& log) {
  error.clear();
  if (!rf_write) return fail(error, "COEX init requires RF write callback (PHY not ready)");
  if (log) rtw8852a_coex_log_status(proxy, "pre-coex_init", log);

  // ---- rtw8852a_btc_set_rfe: RFE1 is odd => 2 antennas => SHARED ----
  const unsigned ant_num = rfe_type > 0 ? ((rfe_type % 2u) ? 2u : 3u) : 2u;
  const bool shared_ant = ant_num == 2;

  // ---- rtw89_mac_coex_init, RTW89_MAC_AX_COEX_RTK_MODE + INNER ----
  // write8_set(R_AX_GPIO_MUXCFG, B_AX_ENBT=bit5)
  if (!rmw8(proxy, kGpioMuxCfg, 0, 0x20u, error, "PTA GPIO ENBT")) return false;
  // write8_set(R_AX_BTC_FUNC_EN, B_AX_PTA_WL_TX_EN=bit1)
  if (!rmw8(proxy, kRaxBtcFuncEn, 0, 0x02u, error, "PTA_WL_TX_EN")) return false;
  // write8_set(R_AX_BT_COEX_CFG_2+1, B_AX_GNT_BT_POLARITY>>8 = byte bit0)
  if (!rmw8(proxy, kRaxBtCoexCfg2 + 1, 0, 0x01u, error, "GNT_BT_POLARITY byte1")) return false;
  // write8_set(R_AX_CSR_MODE, STATIS_BT_EN bit2 | WL_ACT_MSK bit3)
  if (!rmw8(proxy, kRaxCsrMode, 0, 0x0cu, error, "CSR_MODE STATIS_BT_EN|WL_ACT_MSK")) return false;
  // write8_set(R_AX_CSR_MODE+2, BT_CNT_RST>>16 = byte bit0)
  if (!rmw8(proxy, kRaxCsrMode + 2, 0, 0x01u, error, "CSR_MODE BT_CNT_RST byte2")) return false;
  // write8_clr(R_AX_TRXPTCL_RESP_0+3, RSP_CHK_BTCCA>>24 = byte bit1)
  if (!rmw8(proxy, kTrxptclResp0 + 3, 0x02u, 0, error, "clear RSP_CHK_BTCCA byte3")) return false;
  // CCA_CFG_0: set BTCCA_EN bit5, clear BTCCA_BRK_TXOP_EN bit9.
  if (!rmw16(proxy, kCcaCfg0, 0x0200u, 0x0020u, error, "CCA_CFG_0 BTCCA_EN/BRK_TXOP")) return false;

  // LTE indirect: read R_AX_LTE_SW_CFG_2, retain only B_AX_WL_RX_CTRL bit8, write back.
  bool lte_ready = false;
  std::uint32_t lte_sw_cfg2 = 0;
  if (!lte_read(proxy, kRaxLteSwCfg2, lte_sw_cfg2, error, lte_ready, "LTE_SW_CFG_2 read")) return false;
  const std::uint32_t lte_before = lte_sw_cfg2;
  lte_sw_cfg2 &= 0x00000100u;
  bool lte_write_ready = false;
  if (!lte_write(proxy, kRaxLteSwCfg2, lte_sw_cfg2, error, lte_write_ready, "LTE_SW_CFG_2 write")) return false;
  if (!lte_ready || !lte_write_ready) {
    if (log) log(std::string("rtw8852a: WARNING COEX LTE ready poll timed out (read_ready=") +
                 (lte_ready ? "1" : "0") + " write_ready=" + (lte_write_ready ? "1" : "0") +
                 ", 50ms each); Linux would return error here; continuing deterministic PTA programming");
  }

  // pta_mode=RTK_MODE (MAC_AX_BT_MODE_0_3=0): clear BTMODE bits7:6.
  if (!rmw8(proxy, kGpioMuxCfg, 0xc0u, 0, error, "GPIO BTMODE=RTK_MODE")) return false;
  // TDMA_MODE |= RTK_BT_ENABLE bit0.
  if (!rmw8(proxy, kRaxTdmaMode, 0, 0x01u, error, "TDMA RTK_BT_ENABLE")) return false;
  // BT_COEX_CFG_5[5:0] = MAC_AX_RTK_RATE(5).
  if (!rmw8(proxy, kRaxBtCoexCfg5, 0x3fu, 0x05u, error, "BT_COEX_CFG_5 RTK_RATE=5")) return false;
  // direction=INNER on GPIO_MUXCFG+1: clear bit2, set bit1.
  if (!rmw8(proxy, kGpioMuxCfg + 1, 0x04u, 0x02u, error, "GPIO MUXCFG+1 direction INNER")) return false;

  // ---- rtw8852a_btc_init_cfg after rtw89_mac_coex_init ----
  // btc_set_wl_pri(TX_RESP,true): R_BTC_BT_COEX_MSK_TABLE |= BIT(3).
  if (!rmw32(proxy, kBtcBtCoexMskTable, 0, 0x08u, error, "WL TX_RESP hi-priority")) return false;
  // btc_set_wl_pri(BEACON,true): R_AX_WL_PRI_MSK |= BIT(8).
  if (!rmw32(proxy, kRaxWlPriMsk, 0, 0x100u, error, "WL BEACON hi-priority")) return false;

  // RF gnt debug off: RR_WLSEL(0x02)=0 on both paths, mask0xfffff.
  for (std::uint8_t path = 0; path < 2; ++path) {
    if (!rf_write(path, 0x02, 0xfffffu, 0, error)) {
      return fail(error, "COEX RF RR_WLSEL write failed on path " + std::to_string(path) + ": " + error);
    }
  }
  // TRX mask table.  BTC_BT_SS_GROUP=0, BTC_BT_TX_GROUP=2.
  // RFE1=>shared: A S0 group=0x5ff, B S1 group=0x5ff, A TX group=0x5ff.
  // Dedicated/3-ant branch: A/B SS group=0x5df only.
  if (shared_ant) {
    if (!set_trx_mask(rf_write, 0, 0, 0x5ffu, error, "RF path A BT_SS_GROUP")) return false;
    if (!set_trx_mask(rf_write, 1, 0, 0x5ffu, error, "RF path B BT_SS_GROUP")) return false;
    if (!set_trx_mask(rf_write, 0, 2, 0x5ffu, error, "RF path A BT_TX_GROUP")) return false;
  } else {
    if (!set_trx_mask(rf_write, 0, 0, 0x5dfu, error, "RF path A BT_SS_GROUP(3-ant)")) return false;
    if (!set_trx_mask(rf_write, 1, 0, 0x5dfu, error, "RF path B BT_SS_GROUP(3-ant)")) return false;
  }

  // PTA break table then enable BT counters: CSR_MODE |= BT_CNT_RST(16)|STATIS_BT_EN(2).
  if (!wr32(proxy, kRtcBreakTable, kBtcBreakParam, error, "BTC_BREAK_TABLE")) return false;
  if (!rmw32(proxy, kRaxCsrMode, 0, (1u << 16) | (1u << 2), error, "CSR_MODE BT_CNT_RST|STATIS_BT_EN")) return false;

  if (log) {
    std::ostringstream out;
    out << "rtw8852a: COEX init complete (Linux btc_ntfy_init deterministic MAC/RF subset): rfe_type=0x"
        << hx(rfe_type, 2) << " ant_num=" << ant_num << " ant_type=" << (shared_ant ? "SHARED" : "DEDICATED_3ANT")
        << " pta_mode=RTK_MODE direction=INNER LTE_SW_CFG_2 " << hx(lte_before) << "->" << hx(lte_sw_cfg2)
        << " LTE_ready read/write=" << (lte_ready ? 1 : 0) << '/' << (lte_write_ready ? 1 : 0)
        << " host_btc_fw_h2c=not_implemented";
    log(out.str());
    rtw8852a_coex_log_status(proxy, "post-coex_init", log);
  }
  error.clear();
  return true;
}

} // namespace rtw89::ax
