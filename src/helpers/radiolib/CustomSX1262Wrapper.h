#pragma once

#include "CustomSX1262.h"
#include "RadioLibWrappers.h"
#include "SX126xReset.h"

#ifndef USE_SX1262
#define USE_SX1262
#endif

class CustomSX1262Wrapper : public RadioLibWrapper {
public:
  CustomSX1262Wrapper(CustomSX1262& radio, mesh::MainBoard& board) : RadioLibWrapper(radio, board) { }

  void setParams(float freq, float bw, uint8_t sf, uint8_t cr) override {
    ((CustomSX1262 *)_radio)->setFrequency(freq);
    ((CustomSX1262 *)_radio)->setSpreadingFactor(sf);
    ((CustomSX1262 *)_radio)->setBandwidth(bw);
    ((CustomSX1262 *)_radio)->setCodingRate(cr);
    updatePreamble(sf);
    PacketMillis pm = calcMaxPacketMillis(sf, bw, cr, preambleLengthForSF(sf));
    ((CustomSX1262 *)_radio)->setPreambleMillis(pm.preambleMillis);
    ((CustomSX1262 *)_radio)->setMaxPayloadMillis(pm.payloadMillis);
    cacheModem(freq, bw, sf, cr);   // remember live channel for reinitRadio()
  }

  // Tier-2 Rx-stall recovery: re-run the full chip init over SPI (std_init re-writes every
  // config register). begin() also toggles P_LORA_RESET, but that pad is not routed to the
  // chip's NRST on these boards, so this is effectively an over-SPI reconfigure rather than
  // a hardware reset. Then restore the live channel/power and re-arm Rx. Used when a plain
  // standby+startReceive (restartRecv) hasn't cleared the wedge.
  bool reinitRadio() override {
    if (!((CustomSX1262 *)_radio)->std_init()) {   // spi=NULL: reconfigure, don't re-begin the shared bus
      MESH_DEBUG_PRINTLN("CustomSX1262Wrapper: reinitRadio std_init failed");
      return false;
    }
    if (_cfg_modem) setParams(_cfg_freq, _cfg_bw, _cfg_sf, _cfg_cr);   // restore running channel (not LORA_* defaults)
    if (_cfg_tx)    setTxPower(_cfg_tx_dbm);
  #ifdef SX126X_RX_BOOSTED_GAIN
    setRxBoostedGainMode(SX126X_RX_BOOSTED_GAIN);
  #endif
    return restartRecv();   // standby + startReceive, sets state
  }

  bool isReceivingPacket() override {
    return ((CustomSX1262 *)_radio)->isReceiving();
  }

  // Rx-stall recovery hook: clear any latched SX1262 device errors (PLL/XOSC/image-cal
  // etc. that can wedge the state machine). Called by RadioLibWrapper::restartRecv()
  // between standby() and startReceive(); modem config survives, so nothing is lost.
  void clearChipErrors() override { ((CustomSX1262 *)_radio)->clearDeviceErrors(); }

  // Live, read-only liveness probe for the idle-wedge watchdog. Uses GetStatus + GetDeviceErrors
  // (both read-only SPI commands that do NOT change the radio mode), so it is safe to call while
  // the radio sits armed in Rx. Returns false when the chip is NOT genuinely receiving: a latched
  // device error (PLL/XOSC/image-cal etc.), a chip that has fallen out of Rx mode, or a dead/BUSY-
  // stuck SPI bus (status reads back as all-zero / all-ones). Skipped mid-packet by the caller.
  bool probeRadioLive() override {
    CustomSX1262* r = (CustomSX1262 *)_radio;
    if (r->getDeviceErrors() != 0) return false;        // latched state-machine error == wedged
    uint8_t chipMode = (r->getStatus() >> 4) & 0x07;    // SX126x GetStatus bits [6:4]: 0x5 = RX
    return (chipMode == 0x05);
  }
  float getCurrentRSSI() override {
    return ((CustomSX1262 *)_radio)->getRSSI(false);
  }
  float getLastRSSI() const override { return ((CustomSX1262 *)_radio)->getRSSI(); }
  float getLastSNR() const override { return ((CustomSX1262 *)_radio)->getSNR(); }

  float packetScore(float snr, int packet_len) override {
    int sf = ((CustomSX1262 *)_radio)->spreadingFactor;
    return packetScoreInt(snr, sf, packet_len);
  }
  uint8_t getSpreadingFactor() const override { return ((CustomSX1262 *)_radio)->spreadingFactor; }
  virtual void powerOff() override {
    ((CustomSX1262 *)_radio)->sleep(false);
  }

  bool setRxBoostedGainMode(bool en) override {
    return ((CustomSX1262 *)_radio)->setRxBoostedGainMode(en) == RADIOLIB_ERR_NONE;
  }
  bool getRxBoostedGainMode() const override {
    return ((CustomSX1262 *)_radio)->getRxBoostedGainMode();
  }

#ifdef SPECTRUM_ANALYZER
  // Take the radio from the mesh for a sweep. The mesh loop must be held while owned
  // (companion main.cpp does this via UITask::ownsRadio()).
  bool spectrumBegin() {
    idle();
    return ((CustomSX1262 *)_radio)->spectrumBegin();
  }
  int16_t spectrumSample(uint32_t hz) { return ((CustomSX1262 *)_radio)->spectrumSample(hz); }
  void spectrumEnd(float freq, float bw, uint8_t sf, uint8_t cr) {
    _radio->standby();
    setParams(freq, bw, sf, cr);
  #ifdef SX126X_RX_BOOSTED_GAIN
    setRxBoostedGainMode(SX126X_RX_BOOSTED_GAIN);
  #endif
    startRecv();
  }
#endif

  void doResetAGC() override { sx126xResetAGC((SX126x *)_radio, getRxBoostedGainMode()); }
};
