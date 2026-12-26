// Copyright (c) 2026-2026, ISIA Lab (UMONS)
// SPDX-License-Identifier: Apache-2.0

#ifndef GLOBALS_H
#define GLOBALS_H

#define VERSION "iFCH-logger v1.3"

#define MOV_REQ_FIRMWARE "iFCH GATT"
#define MOV_MIN_VER_MAJOR 1
#define MOV_MIN_VER_MINOR 10

#include <vector>
#include <map>
#include <string>
#include <cstring>
#include <cstdarg>

#include <esp_log.h>

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

// Check that we are building for a supported target platform
#ifndef CONFIG_IDF_TARGET_ESP32S3
#error "Unsupported target platform."
#endif

#define MAX_CONNECT_FAILURES 5
#define FAILURE_DELAY_MIN 2
#define CONNECT_RETRY_DELAY_MS 5000
#define LONG_FAILURE_DELAY_MIN 20
#define INTERACTION_DELAY_S 30
#define FACTORY_RESET_CODE "iFCH factory RST"

#define UTC_RESET_THRESHOLD_US 300'000'000'000'000LL // ~9.5 years

// Global configuration parameters
struct Config
{
    bool initialized = false;

    // JSON config fields
    uint16_t fetchIntervalMin = 1;        // Duration in minutes to wait between Movesense data fetches
    uint16_t rotationIntervalMin = 1;     // Duration in minutes to wait between Movesense log rotations
    std::vector<std::string> sensorPaths; // Paths to the sensors to log
    std::string address = "";             // Movesense BLE address
};

// Current record state
struct Record
{
    uint32_t lastFetch = 0; // Last time data was fetched in UNIX format
    uint16_t id = 0;        // Current record ID
    uint16_t part = 0;      // Current part of the record
    uint32_t fetchId = 0;   // Current fetch ID
    bool logging = false;   // Are we currently logging
};

// These will be saved to the SD card
extern struct Record record;
extern struct Config config;

// These are saved to the RTC registers and persist across deep sleep cycles
extern RTC_NOINIT_ATTR uint8_t connectFailureCount;

// Notification queues for GATT messages
extern QueueHandle_t responseQueue;
extern QueueHandle_t dataQueue;
extern QueueHandle_t logQueue;

#endif // GLOBALS_H