// Copyright (c) 2026-2026, ISIA Lab (UMONS)
// SPDX-License-Identifier: Apache-2.0

#include "utils.h"

#include "led_strip.h"
#include "serial_com.h"
#include "memory.h"
#include "rtc_time.h"
#include "ble_com.h"

#include <cstdlib>
#include <freertos/semphr.h>

static bool readNullTerminatedField(const uint8_t *buffer, uint8_t len, uint8_t *offset, const char **field)
{
    if (buffer == nullptr || offset == nullptr || field == nullptr || *offset >= len)
    {
        return false;
    }

    uint8_t start = *offset;
    while (*offset < len && buffer[*offset] != '\0')
    {
        (*offset)++;
    }

    if (*offset >= len)
    {
        return false;
    }

    *field = (const char *)(buffer + start);
    (*offset)++; // Skip null terminator.
    return true;
}

static bool checkMinVersion(const char *version, int minMajor, int minMinor)
{
    if (version == nullptr)
    {
        return false;
    }

    char *end = nullptr;
    long major = strtol(version, &end, 10);
    if (end == version || major < 0 || *end != '.')
    {
        return false;
    }

    const char *minorStart = end + 1;
    long minor = strtol(minorStart, &end, 10);
    if (end == minorStart || minor < 0)
    {
        return false;
    }

    if (major > minMajor)
    {
        return true;
    }
    if (major < minMajor)
    {
        return false;
    }

    return minor >= minMinor;
}

bool validateMovesenseHello(uint8_t *helloBuffer, uint8_t &helloLength)
{
    static const char *expectedAppName = MOV_REQ_FIRMWARE;

    if (helloBuffer == nullptr || helloLength == 0 || helloBuffer[0] != 1)
    {
        logError("validateMovesenseHello", "Invalid HELLO payload buffer");
        return false;
    }

    uint8_t offset = 1;
    const char *serial = nullptr;
    const char *device = nullptr;
    const char *address = nullptr;
    const char *appAndLib = nullptr;
    const char *appVersion = nullptr;

    if (!readNullTerminatedField(helloBuffer, helloLength, &offset, &serial) ||
        !readNullTerminatedField(helloBuffer, helloLength, &offset, &device) ||
        !readNullTerminatedField(helloBuffer, helloLength, &offset, &address) ||
        !readNullTerminatedField(helloBuffer, helloLength, &offset, &appAndLib) ||
        !readNullTerminatedField(helloBuffer, helloLength, &offset, &appVersion))
    {
        logError("validateMovesenseHello", "Malformed HELLO payload");
        return false;
    }

    // Check if the app name matches the expected app name
    uint8_t compareLen = strlen(appAndLib) < strlen(expectedAppName) ? strlen(appAndLib) : strlen(expectedAppName);

    if (strncmp(appAndLib, expectedAppName, compareLen) != 0)
    {
        char appName[32] = {0};
        uint8_t copyLen = (strlen(appAndLib) < sizeof(appName) - 1) ? strlen(appAndLib) : sizeof(appName) - 1;
        memcpy(appName, appAndLib, copyLen);
        logWarning("validateMovesenseHello", "Unexpected app name: %s, required: %s", appName, expectedAppName);
        return false;
    }

    // Check if the app version meets the minimum required version
    if (!checkMinVersion(appVersion, MOV_MIN_VER_MAJOR, MOV_MIN_VER_MINOR))
    {
        logError("validateMovesenseHello", "Unsupported app version: %s (requires >= %d.%d)", appVersion, MOV_MIN_VER_MAJOR, MOV_MIN_VER_MINOR);
        return false;
    }

    // Format the HELLO buffer to contain all the fields separated by ;
    uint8_t formattedOffset = 0;

    memcpy(helloBuffer + formattedOffset, serial, strlen(serial));
    formattedOffset += strlen(serial) + 1;
    helloBuffer[formattedOffset - 1] = ';'; // Replace null terminator with ;

    memcpy(helloBuffer + formattedOffset, device, strlen(device));
    formattedOffset += strlen(device) + 1;
    helloBuffer[formattedOffset - 1] = ';'; // Replace null terminator with ;

    memcpy(helloBuffer + formattedOffset, address, strlen(address));
    formattedOffset += strlen(address) + 1;
    helloBuffer[formattedOffset - 1] = ';'; // Replace null terminator with ;

    memcpy(helloBuffer + formattedOffset, appAndLib, strlen(appAndLib));
    formattedOffset += strlen(appAndLib) + 1;
    helloBuffer[formattedOffset - 1] = ';'; // Replace null terminator with ;

    memcpy(helloBuffer + formattedOffset, appVersion, strlen(appVersion));
    formattedOffset += strlen(appVersion);
    helloBuffer[formattedOffset] = '\0'; // Replace null terminator with \0

    helloLength = formattedOffset;

    return true;
}

static led_strip_handle_t rgb_led = nullptr;
i2c_master_bus_handle_t i2c_handle = nullptr;

// Structure for blink parameters
typedef struct
{
    bool shutdown;
    uint8_t r_val;
    uint8_t g_val;
    uint8_t b_val;
    uint8_t times;
    uint32_t duration;
} blink_params_t;

// Log entry structure for SD card logging
typedef struct
{
    char type[16];
    char tag[64];
    char message[LOG_BUFFER_SIZE];
    bool is_shutdown_cmd;
    bool defer_timestamp;
} log_entry_t;

static QueueHandle_t blink_queue = nullptr;
static TaskHandle_t blink_task_handle = nullptr;
static TaskHandle_t waiting_for_blink_task = nullptr;
static bool blink_queue_open = false;

static QueueHandle_t log_queue = nullptr;
static TaskHandle_t log_task_handle = nullptr;
static TaskHandle_t waiting_for_log_task = nullptr;
static bool log_queue_open = false;

static SemaphoreHandle_t blink_queue_mutex = nullptr;
static SemaphoreHandle_t log_queue_mutex = nullptr;

enum class QueueSendResult
{
    SENT,
    UNAVAILABLE,
    BUSY,
    FULL
};

static QueueSendResult sendToQueue(SemaphoreHandle_t mutex, QueueHandle_t &queue, bool &open, const void *entry)
{
    if (mutex == nullptr)
    {
        return QueueSendResult::UNAVAILABLE;
    }
    if (xSemaphoreTake(mutex, 0) != pdTRUE)
    {
        return QueueSendResult::BUSY;
    }

    QueueSendResult result = QueueSendResult::UNAVAILABLE;
    if (open && queue != nullptr)
    {
        result = xQueueSend(queue, entry, 0) == pdPASS ? QueueSendResult::SENT : QueueSendResult::FULL;
    }
    xSemaphoreGive(mutex);
    return result;
}

static void reportQueueSendFailure(const char *tag, QueueSendResult result)
{
    if (result == QueueSendResult::UNAVAILABLE)
    {
        ESP_LOGE(tag, "Queue unavailable, entry discarded");
    }
    else if (result == QueueSendResult::BUSY)
    {
        ESP_LOGE(tag, "Queue mutex busy, entry discarded");
    }
    else if (result == QueueSendResult::FULL)
    {
        ESP_LOGE(tag, "Queue full, entry discarded");
    }
}

// Task function for processing log queue
static void log_task(void *params)
{
    log_entry_t log_entry;

    ESP_LOGI("log_task", "Log task started");

    while (true)
    {
        // Wait for a log entry from the queue
        if (xQueueReceive(log_queue, &log_entry, portMAX_DELAY) == pdTRUE)
        {
            if (log_entry.is_shutdown_cmd)
            {
                ESP_LOGI("log_task", "Shutdown command received");
                break;
            }

            if (log_entry.defer_timestamp)
            {
                uint32_t logTime = getUNIXTime();
                std::string stag = std::string(log_entry.type) + ":" + std::to_string(logTime) + ":" + std::string(log_entry.tag);

                strncpy(log_entry.tag, stag.c_str(), sizeof(log_entry.tag) - 1);
                log_entry.tag[sizeof(log_entry.tag) - 1] = '\0';
            }

            // Write to SD card if file is open
            writeToLogFile(log_entry.tag, log_entry.message);
        }
    }

    ESP_LOGI("log_task", "Log task shutting down gracefully");

    // Notify the waiting task that we're done
    if (waiting_for_log_task != nullptr)
    {
        xTaskNotifyGive(waiting_for_log_task);
    }

    // Clean up and delete ourselves
    log_task_handle = nullptr;
    vTaskDelete(NULL);
}

void ledWrite_(uint8_t r_val, uint8_t g_val, uint8_t b_val)
{
    if (rgb_led == nullptr)
    {
        ESP_LOGE("ledWrite", "LED strip not initialized");
        return;
    }

    // Set the RGB values for the LED
    esp_err_t rc;
    rc = led_strip_set_pixel(rgb_led, 0, r_val, g_val, b_val);
    if (rc != ESP_OK)
    {
        ESP_LOGE("ledWrite", "Failed to set pixel color: %s", esp_err_to_name(rc));
        return;
    }
    rc = led_strip_refresh(rgb_led);
    if (rc != ESP_OK)
    {
        ESP_LOGE("ledWrite", "Failed to refresh LED strip: %s", esp_err_to_name(rc));
        return;
    }
}

void ledWrite_(bool enable)
{
    if (enable)
    {
        ledWrite_(RGB_MAX, RGB_MAX, RGB_MAX); // White color
    }
    else
    {
        ledWrite_(0, 0, 0); // Turn off the LED
    }
}

// Task function for processing blink queue
static void blink_task(void *params)
{
    blink_params_t blink_params;

    ESP_LOGI("blink_task", "Blink task started");

    while (true)
    {
        // Wait for a blink request from the queue
        if (xQueueReceive(blink_queue, &blink_params, portMAX_DELAY) == pdTRUE)
        {
            if (blink_params.shutdown)
            {
                ESP_LOGI("blink_task", "Shutdown command received");
                break;
            }

            if (blink_params.times == 0)
            {
                // If times is 0, just set the LED color without blinking
                ledWrite_(blink_params.r_val, blink_params.g_val, blink_params.b_val);
            }
            else
            {
                // Execute the blink sequence (check for shutdown between blinks)
                for (uint8_t i = 0; i < blink_params.times; i++)
                {
                    ledWrite_(blink_params.r_val, blink_params.g_val, blink_params.b_val);
                    vTaskDelay(pdMS_TO_TICKS(blink_params.duration));

                    ledWrite_(false);
                    vTaskDelay(pdMS_TO_TICKS(blink_params.duration));
                }
            }
        }
    }

    // Ensure LED is off before shutdown
    ledWrite_(false);

    ESP_LOGI("blink_task", "Blink task shutting down gracefully");

    // Notify the waiting task that we're done
    if (waiting_for_blink_task != nullptr)
    {
        xTaskNotifyGive(waiting_for_blink_task);
    }

    // Clean up and delete ourselves
    blink_task_handle = nullptr;
    vTaskDelete(NULL);
}

// Function to gracefully shutdown the log task
void shutdownLogTask(uint32_t timeout_ms)
{
    if (log_queue_mutex == nullptr)
    {
        ESP_LOGW("shutdownLogTask", "Queue mutex not initialized");
        return;
    }

    xSemaphoreTake(log_queue_mutex, portMAX_DELAY);
    if (!log_queue_open || log_task_handle == nullptr)
    {
        xSemaphoreGive(log_queue_mutex);
        ESP_LOGW("shutdownLogTask", "Log task not running");
        return;
    }

    ESP_LOGI("shutdownLogTask", "Requesting log task shutdown");
    log_queue_open = false;

    // Store current task handle so log task can notify us
    waiting_for_log_task = xTaskGetCurrentTaskHandle();

    // Send shutdown command to queue
    log_entry_t shutdown_cmd = {
        .type = "",
        .tag = "",
        .message = "",
        .is_shutdown_cmd = true,
        .defer_timestamp = false};
    BaseType_t result = xQueueSend(log_queue, &shutdown_cmd, 0);
    xSemaphoreGive(log_queue_mutex);
    if (result != pdPASS)
    {
        ESP_LOGE("shutdownLogTask", "Failed to queue shutdown command");
    }

    // Wait for task completion notification
    uint32_t notification = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(timeout_ms));

    waiting_for_log_task = nullptr;

    if (notification > 0)
    {
        ESP_LOGI("shutdownLogTask", "Log task shutdown completed gracefully");
    }
    else
    {
        ESP_LOGW("shutdownLogTask", "Log task shutdown timeout, forcing termination");

        // Clean up and delete the log task
        if (log_task_handle != nullptr)
        {
            vTaskDelete(log_task_handle);
            log_task_handle = nullptr;
        }
    }

    // Clean up resources
    xSemaphoreTake(log_queue_mutex, portMAX_DELAY);
    if (log_queue != nullptr)
    {
        vQueueDelete(log_queue);
        log_queue = nullptr;
    }
    xSemaphoreGive(log_queue_mutex);
}

// Function to gracefully shutdown the blink task
void shutdownBlinkTask(uint32_t timeout_ms)
{
    if (blink_queue_mutex == nullptr)
    {
        ESP_LOGW("shutdownBlinkTask", "Queue mutex not initialized");
        return;
    }

    xSemaphoreTake(blink_queue_mutex, portMAX_DELAY);
    if (!blink_queue_open || blink_task_handle == nullptr)
    {
        xSemaphoreGive(blink_queue_mutex);
        ESP_LOGW("shutdownBlinkTask", "Blink task not running");
        return;
    }

    ESP_LOGI("shutdownBlinkTask", "Requesting blink task shutdown");
    blink_queue_open = false;

    // Store current task handle so blink task can notify us
    waiting_for_blink_task = xTaskGetCurrentTaskHandle();

    // Send shutdown command to queue (in case task is waiting for queue items)
    blink_params_t shutdown_cmd = {
        .shutdown = true,
        .r_val = 0,
        .g_val = 0,
        .b_val = 0,
        .times = 0,
        .duration = 0};
    BaseType_t result = xQueueSend(blink_queue, &shutdown_cmd, 0);
    xSemaphoreGive(blink_queue_mutex);
    if (result != pdPASS)
    {
        ESP_LOGE("shutdownBlinkTask", "Failed to queue shutdown command");
    }

    // Wait for task completion notification
    uint32_t notification = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(timeout_ms));

    waiting_for_blink_task = nullptr;

    if (notification > 0)
    {
        ESP_LOGI("shutdownBlinkTask", "Blink task shutdown completed gracefully");
    }
    else
    {
        ESP_LOGW("shutdownBlinkTask", "Blink task shutdown timeout, forcing termination");
        if (blink_task_handle != nullptr)
        {
            vTaskDelete(blink_task_handle);
            blink_task_handle = nullptr;
        }
    }

    // Clean up resources
    xSemaphoreTake(blink_queue_mutex, portMAX_DELAY);
    if (blink_queue != nullptr)
    {
        vQueueDelete(blink_queue);
        blink_queue = nullptr;
    }
    xSemaphoreGive(blink_queue_mutex);
}

void ledWrite(uint8_t r_val, uint8_t g_val, uint8_t b_val)
{
    // Prepare blink parameters
    blink_params_t params = {
        .shutdown = false,
        .r_val = r_val,
        .g_val = g_val,
        .b_val = b_val,
        .times = 0,
        .duration = 0};

    // Try to queue the blink request
    QueueSendResult result = sendToQueue(blink_queue_mutex, blink_queue, blink_queue_open, &params);
    if (result == QueueSendResult::UNAVAILABLE)
    {
        logError("ledWrite", "Blink queue not initialized");
    }
    else if (result != QueueSendResult::SENT)
    {
        reportQueueSendFailure("ledWrite", result);
    }
    else
    {
        ESP_LOGD("ledWrite", "LED request queued (R:%d G:%d B:%d)",
                 r_val, g_val, b_val);
    }
}

void ledWrite(bool enable)
{
    if (enable)
    {
        ledWrite(RGB_MAX, RGB_MAX, RGB_MAX); // White color
    }
    else
    {
        ledWrite(0, 0, 0); // Turn off the LED
    }
}

void blink(uint8_t r_val, uint8_t g_val, uint8_t b_val, uint8_t times, uint32_t duration)
{
    // Prepare blink parameters
    blink_params_t params = {
        .shutdown = false,
        .r_val = r_val,
        .g_val = g_val,
        .b_val = b_val,
        .times = times,
        .duration = duration};

    // Try to queue the blink request
    QueueSendResult result = sendToQueue(blink_queue_mutex, blink_queue, blink_queue_open, &params);
    if (result == QueueSendResult::UNAVAILABLE)
    {
        logError("blink", "Blink queue not initialized");
    }
    else if (result != QueueSendResult::SENT)
    {
        reportQueueSendFailure("blink", result);
    }
    else
    {
        ESP_LOGD("blink", "Blink request queued (R:%d G:%d B:%d times:%d duration:%lu)",
                 r_val, g_val, b_val, times, duration);
    }
}

void errorReset()
{
    // Short quick blink
    logInfo("errorReset", "Error detected, resetting board");
    blink(COLOR_ERROR, 10, 50);

    shutdownBlinkTask(RESET_TIMEOUT_MS);
    shutdownLogTask(RESET_TIMEOUT_MS);

    disconnectMovesense();

    // Reset and restart board
    esp_restart();
}

static led_strip_handle_t setupLED(void)
{
    // LED strip general initialization, according to your led board design
    led_strip_config_t strip_config = {
        .strip_gpio_num = RGB_LED_PIN, // The GPIO that connected to the LED strip's data line
        .max_leds = 1,                 // The number of LEDs in the strip,
        .led_model = LED_MODEL_WS2812, // LED strip model
        // set the color order of the strip: GRB
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,
        .timings = {},
        .flags = {
            .invert_out = false, // don't invert the output signal
        }};

    // LED strip backend configuration: RMT
    led_strip_rmt_config_t rmt_config = {};
    rmt_config.clk_src = RMT_CLK_SRC_DEFAULT;        // different clock source can lead to different power consumption
    rmt_config.resolution_hz = LED_STRIP_RMT_RES_HZ; // RMT counter clock frequency
    rmt_config.mem_block_symbols = 0;                // the memory block size used by the RMT channel, 0 for auto
    rmt_config.flags.with_dma = true;                // Using DMA can improve performance when driving more LEDs

    // LED Strip object handle
    led_strip_handle_t led_strip;
    esp_err_t rc = led_strip_new_rmt_device(&strip_config, &rmt_config, &led_strip);
    if (rc != ESP_OK)
    {
        ESP_LOGE("setupLED", "Failed to create LED strip object: %s", esp_err_to_name(rc));
        return nullptr; // Return null if the LED strip creation failed
    }

    ESP_LOGI("setupLED", "Created LED strip object with RMT backend");
    return led_strip;
}

static i2c_master_bus_handle_t setupI2C()
{
    i2c_master_bus_config_t i2c_mst_config = {};
    i2c_mst_config.i2c_port = I2C_MASTER_PORT;
    i2c_mst_config.sda_io_num = I2C_MASTER_SDA_IO;
    i2c_mst_config.scl_io_num = I2C_MASTER_SCL_IO;
    i2c_mst_config.clk_source = I2C_CLK_SRC_DEFAULT;
    i2c_mst_config.glitch_ignore_cnt = 7;
    i2c_mst_config.flags.enable_internal_pullup = false;

    i2c_master_bus_handle_t bus_handle;
    int rc = i2c_new_master_bus(&i2c_mst_config, &bus_handle);
    if (rc != ESP_OK)
    {
        ESP_LOGE("setupI2C", "Failed to create I2C bus: %s", esp_err_to_name(rc));
        errorReset();
        return nullptr; // Return null if the I2C bus creation failed
    }

    ESP_LOGI("setupI2C", "Created I2C bus with port %d", I2C_MASTER_PORT);

    return bus_handle;
}

// Initialize the log queue and task
static void initLogTask(void)
{
    xSemaphoreTake(log_queue_mutex, portMAX_DELAY);
    // Create the queue
    log_queue = xQueueCreate(LOG_QUEUE_SIZE, sizeof(log_entry_t));
    if (log_queue == nullptr)
    {
        xSemaphoreGive(log_queue_mutex);
        ESP_LOGE("initLogTask", "Failed to create log queue");
        errorReset();
        return;
    }

    // Create the task
    BaseType_t result = xTaskCreate(
        log_task,             // Task function
        "log_task",           // Task name
        4096,                 // Stack size (larger for file operations)
        nullptr,              // Parameters
        tskIDLE_PRIORITY + 2, // Priority
        &log_task_handle      // Task handle
    );

    if (result != pdPASS)
    {
        ESP_LOGE("initLogTask", "Failed to create log task");
        vQueueDelete(log_queue);
        log_queue = nullptr;
        log_task_handle = nullptr;

        xSemaphoreGive(log_queue_mutex);
        errorReset();
    }
    else
    {
        log_queue_open = true;
        xSemaphoreGive(log_queue_mutex);
        ESP_LOGI("initLogTask", "Log queue and task initialized");
    }
}

// Initialize the blink queue and task
static void initBlinkTask(void)
{
    xSemaphoreTake(blink_queue_mutex, portMAX_DELAY);
    // Create the queue
    blink_queue = xQueueCreate(BLINK_QUEUE_SIZE, sizeof(blink_params_t));
    if (blink_queue == nullptr)
    {
        xSemaphoreGive(blink_queue_mutex);
        ESP_LOGE("initBlinkQueue", "Failed to create blink queue");
        errorReset();
        return;
    }

    // Create the task
    BaseType_t result = xTaskCreate(
        blink_task,           // Task function
        "blink_task",         // Task name
        4096,                 // Stack size
        nullptr,              // Parameters
        tskIDLE_PRIORITY + 1, // Priority
        &blink_task_handle    // Task handle
    );

    if (result != pdPASS)
    {
        ESP_LOGE("initBlinkQueue", "Failed to create blink task");
        vQueueDelete(blink_queue);
        blink_queue = nullptr;
        blink_task_handle = nullptr;

        xSemaphoreGive(blink_queue_mutex);
        errorReset();
    }
    else
    {
        blink_queue_open = true;
        xSemaphoreGive(blink_queue_mutex);
        ESP_LOGI("initBlinkQueue", "Blink queue and task initialized");
    }
}

void setupBoard()
{
    ESP_LOGI("setupBoard", "Setting up ESP board peripherals");

    log_queue_mutex = xSemaphoreCreateMutex();
    blink_queue_mutex = xSemaphoreCreateMutex();
    if (log_queue_mutex == nullptr || blink_queue_mutex == nullptr)
    {
        ESP_LOGE("setupBoard", "Failed to create queue mutexes");
        esp_restart();
        return;
    }

    initLogTask();

    rgb_led = setupLED();

    initBlinkTask();

    i2c_handle = setupI2C();
}

void logBleNotif(const uint8_t type, const uint8_t reference, const uint8_t code, const uint8_t status)
{
    log_entry_t log_entry = {};
    log_entry.is_shutdown_cmd = false;
    log_entry.defer_timestamp = true;

    // Copy type, tag and message safely
    log_entry.type[0] = 'B';
    log_entry.type[1] = '\0';

    const char *tag = "NOTIFY_RX";
    strncpy(log_entry.tag, tag, sizeof(log_entry.tag) - 1);
    log_entry.tag[sizeof(log_entry.tag) - 1] = '\0';

    snprintf(log_entry.message, sizeof(log_entry.message),
             "Message: type=%u reference=%u code=0x%02x status=%u",
             type, reference, code, status);
    log_entry.message[sizeof(log_entry.message) - 1] = '\0';

    QueueSendResult result = sendToQueue(log_queue_mutex, log_queue, log_queue_open, &log_entry);
    if (result != QueueSendResult::SENT)
    {
        reportQueueSendFailure("logBleNotif", result);
    }
}

void logMessage(const char *type, const char *tag, const char *message)
{
    if (log_queue_mutex == nullptr)
    {
        reportQueueSendFailure("logMessage", QueueSendResult::UNAVAILABLE);
        return;
    }
    if (xSemaphoreTake(log_queue_mutex, 0) != pdTRUE)
    {
        reportQueueSendFailure("logMessage", QueueSendResult::BUSY);
        return;
    }
    bool available = log_queue_open && log_queue != nullptr;
    xSemaphoreGive(log_queue_mutex);
    if (!available)
    {
        reportQueueSendFailure("logMessage", QueueSendResult::UNAVAILABLE);
        return;
    }

    uint32_t logTime = getUNIXTime();
    std::string stag = std::string(type) + ":" + std::to_string(logTime) + ":" + std::string(tag);

    log_entry_t log_entry = {};
    log_entry.is_shutdown_cmd = false;
    log_entry.defer_timestamp = false;

    // Copy type, tag and message safely
    strncpy(log_entry.type, type, sizeof(log_entry.type) - 1);
    log_entry.type[sizeof(log_entry.type) - 1] = '\0';

    strncpy(log_entry.tag, stag.c_str(), sizeof(log_entry.tag) - 1);
    log_entry.tag[sizeof(log_entry.tag) - 1] = '\0';

    strncpy(log_entry.message, message, sizeof(log_entry.message) - 1);
    log_entry.message[sizeof(log_entry.message) - 1] = '\0';

    QueueSendResult result = sendToQueue(log_queue_mutex, log_queue, log_queue_open, &log_entry);
    if (result != QueueSendResult::SENT)
    {
        reportQueueSendFailure("logMessage", result);
    }
}

char *formatMessage(const char *fmt, va_list args)
{
    static char buf[LOG_BUFFER_SIZE];
    int len = vsnprintf(buf, sizeof(buf), fmt, args);

    // Check for formatting errors or truncation
    if (len < 0)
    {
        ESP_LOGE("formatMessage", "vsnprintf failed");
        return nullptr;
    }

    if (len >= sizeof(buf))
    {
        ESP_LOGW("formatMessage", "Message truncated (needed %d bytes)", len);
        buf[sizeof(buf) - 1] = '\0'; // Ensure null-termination
    }

    return buf;
}

void logError(const char *tag, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    char *buf = formatMessage(fmt, args);
    va_end(args);

    // Log to console
    ESP_LOGE(tag, "%s", buf);

    logMessage("E", tag, buf);
}

void logInfo(const char *tag, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    char *buf = formatMessage(fmt, args);
    va_end(args);

    // Log to console
    ESP_LOGI(tag, "%s", buf);
    logMessage("I", tag, buf);
}

void logWarning(const char *tag, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    char *buf = formatMessage(fmt, args);
    va_end(args);

    // Log to console
    ESP_LOGW(tag, "%s", buf);
    logMessage("W", tag, buf);
}

bool deleteLog()
{
    shutdownLogTask(RESET_TIMEOUT_MS);

    bool success = true;

    // Create a new log file
    FILE *f = fopen(LOG_FILE, "w");
    if (f == nullptr)
    {
        ESP_LOGE("deleteLog", "Failed to create new log file");
        success = false;
    }
    else
    {
        fclose(f);
    }

    initLogTask();

    return success;
}

bool sendLog()
{
    shutdownLogTask(RESET_TIMEOUT_MS);

    bool success = sendFile(LOG_FILE);

    initLogTask();

    return success;
}

bool retry(std::function<bool()> func, int retries, int delay_ms)
{
    for (int i = 0; i < retries; ++i)
    {
        if (func())
        {
            return true; // Success
        }
        logWarning("retry", "Attempt %d failed", i + 1);
        vTaskDelay(pdMS_TO_TICKS(delay_ms)); // Wait before retrying
    }
    return false; // All retries failed
}
