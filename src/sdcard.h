// Files on the microSD card (mounted at /sdcard by main.cpp) for the caches: whole files, and 16-bit sprites saved raw
// so they load without decoding. Everything fails quietly without a card. Writes go to <path>.part and are renamed
// when complete. Write only between downloads, never while one streams in (see CLAUDE.md, Hardware quirks).
#pragma once
#include <Print.h>
#include "ui.h"

bool sdReady();  // a card is mounted
bool sdSaveFile(const char* path, const void* data, size_t len);
uint8_t* sdLoadFile(const char* path, size_t& len);  // into PSRAM (free() it); nullptr if missing
// A sprite with its save time and a caller's tag. A load fails if the file is missing, the wrong size, or (once the
// clock is set) older than maxAgeS.
bool sdSaveSprite(const char* path, LGFX_Sprite& s, uint32_t tag = 0);
bool sdLoadSprite(const char* path, LGFX_Sprite& s, int w, int h, uint32_t maxAgeS, uint32_t* tag = nullptr);

// The log: everything printed to logOut goes to Serial, and also to a 64 KB PSRAM ring that sdLogFlush appends to
// /sdcard/logs/<date>.log (each line stamped with the time). sdCrashSave copies a core dump left by a crash there too.
// Call both from loop() once the clock is set, and only while no big download streams in.
extern Print& logOut;
void sdLogFlush();
void sdCrashSave();
