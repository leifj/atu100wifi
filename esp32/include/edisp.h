#ifndef _EDISP_H
#define _EDISP_H

#ifdef EDISP

#include <Arduino.h>

// Snapshot of everything the controller knows, rendered on the OLED.
struct AtuStatus {
  bool valid = false;        // at least one ATU LCD frame parsed
  bool power = false;        // controller power state (/api/on)
  bool autoMode = false;     // ATU in automatic tuning mode
  bool txing = false;        // RF present
  bool tuning = false;       // ATU is tuning
  bool resetting = false;    // ATU is resetting
  bool wifiConnected = false;

  char pwrIn[8] = "--";
  char pwrOut[8] = "--";
  char swr[8] = "--";
  char efficiency[8] = "--";
  char inductance[8] = "--";
  char capacitance[8] = "--";

  char ip[16] = "";
  int rssi = 0;
  unsigned long uptime = 0;
  uint32_t freeHeap = 0;
};

bool edispBegin(int sda, int scl, uint32_t freq);
void edispSplash(const char *line1, const char *line2 = nullptr);
void edispRender(const AtuStatus &s, bool force = false);

#endif
#endif
