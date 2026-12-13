// The Bambu printer's camera stream and the timelapse; see printer.cpp. Its status comes from the hub (main.cpp).
#pragma once
#include "ui.h"

void printerBegin();          // starts the camera task; does nothing with PRINTER_IP empty
void printerState(const Printer& p);  // the fetch task's, with each status from the hub: the timelapse follows the layers
void printerCamWant(bool on); // from loop(): stream the camera while it's on screen (stops 30 s after it isn't)
void printerSnapAllow(bool on);  // from loop(): a timelapse frame may open the camera now (no radar/Spotify link)
void printerCamStop();        // stop now, skipping the 30 s linger (another TLS stream needs the RAM)
bool printerCamOpen();        // its TLS connection is open
bool printerCamPump();        // from loop(): hands a new frame to ui.cpp; true if it's worth a redraw
bool printerCamUp();          // a frame arrived in the last 5 s
