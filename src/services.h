// Jellyfin, Pi-hole and the router, polled by one task for the Jellyfin and Network apps; see services.cpp.
#pragma once
#include "ui.h"

void servicesBegin();                      // starts the task; does nothing with none of the three set up
void servicesRead(Jellyfin& jf, NetStats& net);  // from loop(): the latest state
bool servicesPump();                       // from loop(): hands a decoded poster to ui.cpp; true = redraw
void servicesWant(bool jellyfin, bool network, bool devices, int speed, int queries);  // from loop(): which screens show (they poll more then);
// speed, queries: the Speed chart's and the queries graph's windows while they show (uiNetSpeedWin, uiNetQueryWin), else -1
void servicesPause(int seconds);           // pause Pi-hole's blocking for this long; 0 = resume
