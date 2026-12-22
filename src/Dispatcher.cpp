#include "Dispatcher.h"

#if MESH_PACKET_LOGGING
  #include <Arduino.h>
#endif

#include <math.h>

namespace mesh {

#define MAX_RX_DELAY_MILLIS        32000  // 32 seconds
#define MIN_TX_BUDGET_RESERVE_MS   100    // min budget (ms) required before allowing next TX
#define MIN_TX_BUDGET_AIRTIME_DIV  2      // require at least 1/N of estimated airtime as budget before TX

#ifndef NOISE_FLOOR_CALIB_INTERVAL
  #define NOISE_FLOOR_CALIB_INTERVAL   2000     // 2 seconds
#endif

#ifndef RADIO_PROBE_INTERVAL
  #define RADIO_PROBE_INTERVAL   45000   // 45s between idle-wedge liveness probes (cheap read-only SPI)
#endif
#ifndef MAX_CHIP_DEAD_PROBES
  #define MAX_CHIP_DEAD_PROBES   5       // consecutive dead probes (despite recovery) -> reboot backstop
#endif
#ifndef RADIO_REBOOT_DEFER_MS
  #define RADIO_REBOOT_DEFER_MS   3000   // let logs flush / BLE notify before the backstop reboot
#endif

void Dispatcher::begin() {
  n_sent_flood = n_sent_direct = 0;
  n_recv_flood = n_recv_direct = 0;
  n_radio_recover = 0;
  tx_fail_count = 0;
  chip_dead_count = 0;
  radio_reboot_at = 0;
  last_rx_ms = 0;
  next_radio_probe_time = futureMillis(RADIO_PROBE_INTERVAL);
  _err_flags = 0;
  radio_nonrx_start = _ms->getMillis();

  duty_cycle_window_ms = getDutyCycleWindowMs();
  float duty_cycle = 1.0f / (1.0f + getAirtimeBudgetFactor());
  tx_budget_ms = (unsigned long)(duty_cycle_window_ms * duty_cycle);
  last_budget_update = _ms->getMillis();

  _radio->begin();
  prev_isrecv_mode = _radio->isInRecvMode();
}

float Dispatcher::getAirtimeBudgetFactor() const {
  return 1.0;
}

void Dispatcher::updateTxBudget() {
  unsigned long now = _ms->getMillis();
  unsigned long elapsed = now - last_budget_update;

  float duty_cycle = 1.0f / (1.0f + getAirtimeBudgetFactor());
  unsigned long max_budget = (unsigned long)(getDutyCycleWindowMs() * duty_cycle);
  unsigned long refill = (unsigned long)(elapsed * duty_cycle);
  
  if (refill > 0) {
    tx_budget_ms += refill;
    if (tx_budget_ms > max_budget) {
      tx_budget_ms = max_budget;
    }
    last_budget_update = now;
  }
}

int Dispatcher::calcRxDelay(float score, uint32_t air_time) const {
  return (int) ((pow(10, 0.85f - score) - 1.0) * air_time);
}

uint32_t Dispatcher::getCADFailRetryDelay() const {
  return 200;
}
uint32_t Dispatcher::getCADFailMaxDuration() const {
  return 4000;   // 4 seconds
}

void Dispatcher::recoverTxStall() {
  // TX-stall watchdog. A send whose done-IRQ never fires (or whose startTransmit() keeps
  // erroring) leaves the chip wedged, but onSendFinished()/recvRaw() put it back into Rx
  // afterwards -- so isInRecvMode() reports true and the Rx-stall watchdog never sees it.
  // The radio goes silently "TX deaf": every send times out, nothing is recovered, until
  // reboot. Escalate on repeated failures using the same over-SPI ladder as the Rx
  // watchdog (P_LORA_RESET is toggled by begin() but not routed to the chip on these
  // boards, so there is no true hardware reset). Reset by a successful send in loop().
  tx_fail_count++;
  bool ok;
  if (tx_fail_count >= 3) {           // tier 1 didn't clear it -> full re-config over SPI
    ok = _radio->reinitRadio();
    tx_fail_count = 0;
    MESH_DEBUG_PRINTLN("%s Dispatcher: TX stalled, full re-init (%s)", getLogDateTime(), ok ? "ok" : "FAILED");
  } else {                            // tier 1: cheap standby + clear-errors + re-arm Rx
    ok = _radio->restartRecv();
    MESH_DEBUG_PRINTLN("%s Dispatcher: TX stalled, radio re-armed (%s)", getLogDateTime(), ok ? "ok" : "FAILED");
  }
  if (ok) n_radio_recover++;
}

void Dispatcher::checkRadioLiveness() {
  // Idle-wedge watchdog -- return-code based, ported from the Meshtastic SX126x port which is
  // field-proven on this exact hardware. An SX126x can wedge after hours of idle (latched
  // PLL/XOSC/image-cal error, or the state machine dropping out of Rx). The Rx-stall watchdog
  // is blind to it (isInRecvMode() is a *cached* flag that stays RX after the last arm) and the
  // TX-stall watchdog never runs with nothing queued, so the node sits silently deaf.
  //
  // We do NOT poll a chip "health" register: SX126x GetStatus's mode field is unreliable in
  // Rx-continuous and an earlier poll-based probe false-"dead"-ed a healthy radio into a reboot
  // loop. Instead, on an otherwise-idle radio, periodically RE-ARM Rx and trust the arm
  // command's RETURN CODE -- a healthy chip accepts standby+startReceive (restartRecv()->true);
  // a wedged one (BUSY stuck / dead state machine) rejects it (->false). That return code cannot
  // false-positive a working chip. If the re-arm fails, escalate to a full re-init; the reboot
  // backstop is opt-in (RADIO_WEDGE_REBOOT) and only reachable when re-arm AND re-init both fail.
  if (!millisHasNowPassed(next_radio_probe_time)) return;
  next_radio_probe_time = futureMillis(RADIO_PROBE_INTERVAL);
  if (outbound) return;                 // mid-send: leave the radio alone
  if (_radio->isReceiving()) return;    // mid-reception: don't disturb
  // If we've demodulated a packet within the window the chip is provably live -- don't touch it
  // (mirrors Meshtastic's "hearing" skip, so active nodes are never re-armed).
  if (last_rx_ms != 0 && _ms->getMillis() - last_rx_ms < RADIO_PROBE_INTERVAL) return;

  if (_radio->restartRecv()) {          // re-arm accepted -> chip is alive (or just recovered)
    chip_dead_count = 0;
    return;
  }

  // re-arm REJECTED -> genuinely wedged; escalate to a full SPI re-config
  _err_flags |= ERR_EVENT_STARTRX_TIMEOUT;
  chip_dead_count++;
  if (_radio->reinitRadio()) {
    n_radio_recover++;
    MESH_DEBUG_PRINTLN("%s Dispatcher: idle radio wedge recovered by re-init", getLogDateTime());
  } else {
    MESH_DEBUG_PRINTLN("%s Dispatcher: idle radio wedge, re-init FAILED (%d)", getLogDateTime(), (int)chip_dead_count);
  }

#ifdef RADIO_WEDGE_REBOOT
  if (chip_dead_count >= MAX_CHIP_DEAD_PROBES && radio_reboot_at == 0) {
    radio_reboot_at = futureMillis(RADIO_REBOOT_DEFER_MS);   // deferred reboot backstop (opt-in)
    MESH_DEBUG_PRINTLN("%s Dispatcher: radio dead after %d re-inits, scheduling reboot", getLogDateTime(), (int)chip_dead_count);
  }
#endif
}

void Dispatcher::loop() {
#ifdef RADIO_WEDGE_REBOOT
  // Deferred reboot backstop (set by checkRadioLiveness when the chip stays dead). OFF by
  // default: a reboot is only safe once the liveness probe is field-proven never to
  // false-positive a healthy radio -- otherwise a bad probe reboot-loops the board. Enable
  // with -DRADIO_WEDGE_REBOOT only after a clean soak.
  if (radio_reboot_at != 0 && millisHasNowPassed(radio_reboot_at) && outbound == NULL) {
    MESH_DEBUG_PRINTLN("%s Dispatcher: radio unrecoverable, rebooting now", getLogDateTime());
    _radio->rebootBoard();
  }
#endif

  if (millisHasNowPassed(next_floor_calib_time)) {
    _radio->triggerNoiseFloorCalibrate(getInterferenceThreshold());
    _radio->setCADEnabled(getCADEnabled());
    next_floor_calib_time = futureMillis(NOISE_FLOOR_CALIB_INTERVAL);
  }
  _radio->loop();

  checkRadioLiveness();   // idle-wedge watchdog (throttled internally)

  // check for radio 'stuck' in mode other than Rx
  bool is_recv = _radio->isInRecvMode();
  if (is_recv != prev_isrecv_mode) {
    prev_isrecv_mode = is_recv;
    if (!is_recv) {
      radio_nonrx_start = _ms->getMillis();
    } else {
      radio_stall_count = 0;   // recovered: reset the escalation ladder
    }
  }
  if (!is_recv && _ms->getMillis() - radio_nonrx_start > 8000) {   // radio has not been in Rx mode for 8 seconds!
    _err_flags |= ERR_EVENT_STARTRX_TIMEOUT;
    // Rx-stall watchdog. The detection above used to only raise a flag. An SX126x Rx
    // state-machine can wedge after long idle -- the chip drops out of Rx and recvRaw()'s
    // retry only re-issues a bare startReceive() (no standby), which the wedged chip
    // rejects, so it stays silent (no TX or RX) until reboot. begin() does toggle
    // P_LORA_RESET (GPIO22/25), but that pad is not routed to the chip's NRST on these
    // boards, so a true hardware reset isn't available -- recovery is over SPI and escalates:
    //   tier 1 (first ~16 s): standby + clear-errors + startReceive -- cheap, config-safe.
    //   tier 2 (still stuck):  full std_init re-config over SPI + restore live channel.
    radio_stall_count++;
    bool ok;
    if (radio_stall_count >= 3) {           // tier 1 hasn't taken after ~24 s -> full re-init
      ok = _radio->reinitRadio();
      radio_stall_count = 0;                // restart the ladder after the heavy attempt
      MESH_DEBUG_PRINTLN("%s Dispatcher::loop(): radio Rx stalled, full re-init (%s)", getLogDateTime(), ok ? "ok" : "FAILED");
    } else {
      ok = _radio->restartRecv();
      MESH_DEBUG_PRINTLN("%s Dispatcher::loop(): radio Rx stalled, re-armed (%s)", getLogDateTime(), ok ? "ok" : "FAILED");
    }
    if (ok) n_radio_recover++;
    radio_nonrx_start = _ms->getMillis();   // rate-limit: at most one attempt per 8 s
  }

  if (outbound) {  // waiting for outbound send to be completed
    if (_radio->isSendComplete()) {
      long t = _ms->getMillis() - outbound_start;
      total_air_time += t;
      //Serial.print("  airtime="); Serial.println(t);

      updateTxBudget();

      if (t > tx_budget_ms) {
        tx_budget_ms = 0;
      } else {
        tx_budget_ms -= t;
      }

      if (tx_budget_ms < MIN_TX_BUDGET_RESERVE_MS) {
        float duty_cycle = 1.0f / (1.0f + getAirtimeBudgetFactor());
        unsigned long needed = MIN_TX_BUDGET_RESERVE_MS - tx_budget_ms;
        next_tx_time = futureMillis((unsigned long)(needed / duty_cycle));
      } else {
        next_tx_time = _ms->getMillis();
      }

      _radio->onSendFinished();
      tx_fail_count = 0;   // a send actually completed -> chip is transmitting again
      logTx(outbound, 2 + outbound->getPathByteLen() + outbound->payload_len);
      if (outbound->isRouteFlood()) {
        n_sent_flood++;
      } else {
        n_sent_direct++;
      }
      releasePacket(outbound);  // return to pool
      outbound = NULL;
    } else if (millisHasNowPassed(outbound_expiry)) {
      MESH_DEBUG_PRINTLN("%s Dispatcher::loop(): WARNING: outbound packed send timed out!", getLogDateTime());

      _radio->onSendFinished();
      logTxFail(outbound, 2 + outbound->getPathByteLen() + outbound->payload_len);

      releasePacket(outbound);  // return to pool
      outbound = NULL;

      recoverTxStall();   // TX-deaf watchdog: the done-IRQ never fired -> escalate recovery
    } else {
      return;  // can't do any more radio activity until send is complete or timed out
    }

    // going back into receive mode now...
    next_agc_reset_time = futureMillis(getAGCResetInterval());
  }

  if (getAGCResetInterval() > 0 && millisHasNowPassed(next_agc_reset_time)) {
    _radio->resetAGC();
    next_agc_reset_time = futureMillis(getAGCResetInterval());
  }

  // check inbound (delayed) queue
  {
    Packet* pkt = _mgr->getNextInbound(_ms->getMillis());
    if (pkt) {
      processRecvPacket(pkt);
    }
  }
  checkRecv();
  checkSend();
}

bool Dispatcher::tryParsePacket(Packet* pkt, const uint8_t* raw, int len) {
  int i = 0;

  pkt->header = raw[i++];
  if (pkt->getPayloadVer() > PAYLOAD_VER_1) {
    MESH_DEBUG_PRINTLN("%s Dispatcher::checkRecv(): unsupported packet version", getLogDateTime());
    return false;
  }

  if (pkt->hasTransportCodes()) {
    memcpy(&pkt->transport_codes[0], &raw[i], 2); i += 2;
    memcpy(&pkt->transport_codes[1], &raw[i], 2); i += 2;
  } else {
    pkt->transport_codes[0] = pkt->transport_codes[1] = 0;
  }

  pkt->path_len = raw[i++];
  uint8_t path_mode = pkt->path_len >> 6;  // upper 2 bits (legacy firmware: 00)
  if (path_mode == 3) {   // Reserved for future
    MESH_DEBUG_PRINTLN("%s Dispatcher::checkRecv(): unsupported path mode: 3", getLogDateTime());
    return false;
  }

  uint8_t path_byte_len = (pkt->path_len & 63) * pkt->getPathHashSize();
  if (path_byte_len > MAX_PATH_SIZE || i + path_byte_len > len) {
    MESH_DEBUG_PRINTLN("%s Dispatcher::checkRecv(): partial or corrupt packet received, len=%d", getLogDateTime(), len);
    return false;
  }

  memcpy(pkt->path, &raw[i], path_byte_len); i += path_byte_len;

  pkt->payload_len = len - i;  // payload is remainder
  if (pkt->payload_len > sizeof(pkt->payload)) {
    MESH_DEBUG_PRINTLN("%s Dispatcher::checkRecv(): packet payload too big, payload_len=%d", getLogDateTime(), (uint32_t)pkt->payload_len);
    return false;
  }

  memcpy(pkt->payload, &raw[i], pkt->payload_len);

  return true;  // success
}

void Dispatcher::checkRecv() {
  Packet* pkt;
  float score;
  uint32_t air_time;
  {
    uint8_t raw[MAX_TRANS_UNIT+1];
    int len = _radio->recvRaw(raw, MAX_TRANS_UNIT);
    if (len > 0) {
      last_rx_ms = _ms->getMillis();   // proof the chip is live: skips the idle-wedge re-arm
      logRxRaw(_radio->getLastSNR(), _radio->getLastRSSI(), raw, len);

      pkt = _mgr->allocNew();
      if (pkt == NULL) {
        MESH_DEBUG_PRINTLN("%s Dispatcher::checkRecv(): WARNING: received data, no unused packets available!", getLogDateTime());
      } else {
        if (tryParsePacket(pkt, raw, len)) {
          pkt->_snr = _radio->getLastSNR() * 4.0f;
          score = _radio->packetScore(_radio->getLastSNR(), len);
          air_time = _radio->getEstAirtimeFor(len);
          rx_air_time += air_time;
        } else {
          _mgr->free(pkt);  // put back into pool
          pkt = NULL;
        }
      }
    } else {
      pkt = NULL;
    }
  }
  if (pkt) {
    #if MESH_PACKET_LOGGING
    Serial.print(getLogDateTime());
    Serial.printf(": RX, len=%d (type=%d, route=%s, payload_len=%d) SNR=%d RSSI=%d score=%d time=%d", 
            pkt->getRawLength(), pkt->getPayloadType(), pkt->isRouteDirect() ? "D" : "F", pkt->payload_len,
            (int)pkt->getSNR(), (int)_radio->getLastRSSI(), (int)(score*1000), air_time);

    static uint8_t packet_hash[MAX_HASH_SIZE];
    pkt->calculatePacketHash(packet_hash);
    Serial.print(" hash=");
    mesh::Utils::printHex(Serial, packet_hash, MAX_HASH_SIZE);

    if (pkt->getPayloadType() == PAYLOAD_TYPE_PATH || pkt->getPayloadType() == PAYLOAD_TYPE_REQ
        || pkt->getPayloadType() == PAYLOAD_TYPE_RESPONSE || pkt->getPayloadType() == PAYLOAD_TYPE_TXT_MSG) {
      Serial.printf(" [%02X -> %02X]\n", (uint32_t)pkt->payload[1], (uint32_t)pkt->payload[0]);
    } else {
      Serial.printf("\n");
    }
    #endif
    logRx(pkt, pkt->getRawLength(), score);   // hook for custom logging

    if (pkt->isRouteFlood()) {
      n_recv_flood++;

      int _delay = calcRxDelay(score, air_time);
      if (_delay < 50) {
        MESH_DEBUG_PRINTLN("%s Dispatcher::checkRecv(), score delay below threshold (%d)", getLogDateTime(), _delay);
        processRecvPacket(pkt);   // is below the score delay threshold, so process immediately
      } else {
        MESH_DEBUG_PRINTLN("%s Dispatcher::checkRecv(), score delay is: %d millis", getLogDateTime(), _delay);
        if (_delay > MAX_RX_DELAY_MILLIS) {
          _delay = MAX_RX_DELAY_MILLIS;
        }
        _mgr->queueInbound(pkt, futureMillis(_delay)); // add to delayed inbound queue
      }
    } else {
      n_recv_direct++;
      processRecvPacket(pkt);
    }
  }
}

void Dispatcher::processRecvPacket(Packet* pkt) {
  DispatcherAction action = onRecvPacket(pkt);
  if (action == ACTION_RELEASE) {
    _mgr->free(pkt);
  } else if (action == ACTION_MANUAL_HOLD) {
    // sub-class is wanting to manually hold Packet instance, and call releasePacket() at appropriate time
  } else {   // ACTION_RETRANSMIT*
    uint8_t priority = (action >> 24) - 1;
    uint32_t _delay = action & 0xFFFFFF;

    _mgr->queueOutbound(pkt, priority, futureMillis(_delay));
  }
}

void Dispatcher::checkSend() {
  if (_mgr->getOutboundCount(_ms->getMillis()) == 0) return;
  
  updateTxBudget();
  
  uint32_t est_airtime = _radio->getEstAirtimeFor(MAX_TRANS_UNIT);
  if (tx_budget_ms < est_airtime / MIN_TX_BUDGET_AIRTIME_DIV) {
    float duty_cycle = 1.0f / (1.0f + getAirtimeBudgetFactor());
    unsigned long needed = est_airtime / MIN_TX_BUDGET_AIRTIME_DIV - tx_budget_ms;
    next_tx_time = futureMillis((unsigned long)(needed / duty_cycle));
    return;
  }
  
  if (!millisHasNowPassed(next_tx_time)) return;
  if (_radio->isReceiving()) {
    if (cad_busy_start == 0) {
      cad_busy_start = _ms->getMillis();   // record when CAD busy state started
    }

    if (_ms->getMillis() - cad_busy_start > getCADFailMaxDuration()) {
      _err_flags |= ERR_EVENT_CAD_TIMEOUT;

      MESH_DEBUG_PRINTLN("%s Dispatcher::checkSend(): CAD busy max duration reached!", getLogDateTime());
      // channel activity has gone on too long... (Radio might be in a bad state)
      // force the pending transmit below...
    } else {
      next_tx_time = futureMillis(getCADFailRetryDelay());
      return;
    }
  }
  cad_busy_start = 0;  // reset busy state

  outbound = _mgr->getNextOutbound(_ms->getMillis());
  if (outbound) {
    int len = 0;
    uint8_t raw[MAX_TRANS_UNIT];

    raw[len++] = outbound->header;
    if (outbound->hasTransportCodes()) {
      memcpy(&raw[len], &outbound->transport_codes[0], 2); len += 2;
      memcpy(&raw[len], &outbound->transport_codes[1], 2); len += 2;
    }
    raw[len++] = outbound->path_len;
    len += Packet::writePath(&raw[len], outbound->path, outbound->path_len);

    if (len + outbound->payload_len > MAX_TRANS_UNIT) {
      MESH_DEBUG_PRINTLN("%s Dispatcher::checkSend(): FATAL: Invalid packet queued... too long, len=%d", getLogDateTime(), len + outbound->payload_len);
      _mgr->free(outbound);
      outbound = NULL;
    } else {
      memcpy(&raw[len], outbound->payload, outbound->payload_len); len += outbound->payload_len;

      uint32_t max_airtime = _radio->getEstAirtimeFor(len)*3/2;
      outbound_start = _ms->getMillis();
      bool success = _radio->startSendRaw(raw, len);
      if (!success) {
        MESH_DEBUG_PRINTLN("%s Dispatcher::loop(): ERROR: send start failed!", getLogDateTime());

        logTxFail(outbound, outbound->getRawLength());

        releasePacket(outbound);  // return to pool
        outbound = NULL;

        recoverTxStall();   // TX-deaf watchdog: startTransmit() rejected -> escalate recovery
        return;
      }
      outbound_expiry = futureMillis(max_airtime);

    #if MESH_PACKET_LOGGING
      Serial.print(getLogDateTime());
      Serial.printf(": TX, len=%d (type=%d, route=%s, payload_len=%d)", 
            len, outbound->getPayloadType(), outbound->isRouteDirect() ? "D" : "F", outbound->payload_len);
      if (outbound->getPayloadType() == PAYLOAD_TYPE_PATH || outbound->getPayloadType() == PAYLOAD_TYPE_REQ
        || outbound->getPayloadType() == PAYLOAD_TYPE_RESPONSE || outbound->getPayloadType() == PAYLOAD_TYPE_TXT_MSG) {
        Serial.printf(" [%02X -> %02X]\n", (uint32_t)outbound->payload[1], (uint32_t)outbound->payload[0]);
      } else {
        Serial.printf("\n");
      }
    #endif
    }
  }
}

Packet* Dispatcher::obtainNewPacket() {
  auto pkt = _mgr->allocNew();  // TODO: zero out all fields
  if (pkt == NULL) {
    _err_flags |= ERR_EVENT_FULL;
  } else {
    pkt->payload_len = pkt->path_len = 0;
    pkt->_snr = 0;
  }
  return pkt;
}

void Dispatcher::releasePacket(Packet* packet) {
  _mgr->free(packet);
}

void Dispatcher::sendPacket(Packet* packet, uint8_t priority, uint32_t delay_millis) {
  if (!Packet::isValidPathLen(packet->path_len) || packet->payload_len > MAX_PACKET_PAYLOAD) {
    MESH_DEBUG_PRINTLN("%s Dispatcher::sendPacket(): ERROR: invalid packet... path_len=%d, payload_len=%d", getLogDateTime(), (uint32_t) packet->path_len, (uint32_t) packet->payload_len);
    _mgr->free(packet);
  } else {
    _mgr->queueOutbound(packet, priority, futureMillis(delay_millis));
  }
}

// Utility function -- handles the case where millis() wraps around back to zero
//   2's complement arithmetic will handle any unsigned subtraction up to HALF the word size (32-bits in this case)
bool Dispatcher::millisHasNowPassed(unsigned long timestamp) const {
  return (long)(_ms->getMillis() - timestamp) > 0;
}

unsigned long Dispatcher::futureMillis(int millis_from_now) const {
  return _ms->getMillis() + millis_from_now;
}

}