// NMEA2000-library backend on the ESP-IDF TWAI driver.
//
// Replaces NMEA2000_esp32, whose direct register access never transmits on
// an ESP32-D0WD-V3 (rev 3.1): the controller sits in "transmitting" and D32
// never toggles. The IDF driver works on the same pins and transceiver.

#pragma once

#include <string.h>
#include <NMEA2000.h>
#include "driver/twai.h"

class tNMEA2000_twai : public tNMEA2000 {
 public:
  tNMEA2000_twai(gpio_num_t tx, gpio_num_t rx) : tx_(tx), rx_(rx) {}

 protected:
  bool CANOpen() override {
    twai_general_config_t g = TWAI_GENERAL_CONFIG_DEFAULT(tx_, rx_, TWAI_MODE_NORMAL);
    g.tx_queue_len = 40;
    g.rx_queue_len = 40;
    twai_timing_config_t t = TWAI_TIMING_CONFIG_250KBITS();   // NMEA 2000
    twai_filter_config_t f = TWAI_FILTER_CONFIG_ACCEPT_ALL();
    return twai_driver_install(&g, &t, &f) == ESP_OK && twai_start() == ESP_OK;
  }

  bool CANSendFrame(unsigned long id, unsigned char len, const unsigned char *buf,
                    bool /*wait_sent: the driver's TX queue keeps frame order*/) override {
    recoverFromBusOff();
    twai_message_t m = {};
    m.extd = 1;
    m.identifier = id;
    m.data_length_code = len > 8 ? 8 : len;
    memcpy(m.data, buf, m.data_length_code);
    return twai_transmit(&m, 0) == ESP_OK;
  }

  bool CANGetFrame(unsigned long &id, unsigned char &len, unsigned char *buf) override {
    twai_message_t m;
    if (twai_receive(&m, 0) != ESP_OK || m.rtr) return false;
    id = m.identifier;
    len = m.data_length_code > 8 ? 8 : m.data_length_code;
    memcpy(buf, m.data, len);
    return true;
  }

 private:
  // Bus-off stops the controller for good; recover, then restart.
  void recoverFromBusOff() {
    twai_status_info_t s;
    if (twai_get_status_info(&s) != ESP_OK) return;
    if (s.state == TWAI_STATE_BUS_OFF) twai_initiate_recovery();
    else if (s.state == TWAI_STATE_STOPPED) twai_start();
  }

  gpio_num_t tx_, rx_;
};
