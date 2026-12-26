// Copyright (c) 2026-2026, ISIA Lab (UMONS)
// SPDX-License-Identifier: Apache-2.0

#include "movesense.h"

#include "IfchGattClient.h"

#include "common/core/debug.h"
#include "oswrapper/thread.h"

#include "comm_ble_gattsvc/resources.h"
#include "comm_ble/resources.h"
#include "meas_temp/resources.h"
#include "mem_datalogger/resources.h"
#include "mem_logbook/resources.h"

// For auto shutdown
#include "system_mode/resources.h"
#include "system_states/resources.h"
#include "component_led/resources.h"
#include "component_max3000x/resources.h"
#include "ui_ind/resources.h"

// Functions for serializing binary data
#include "meas_acc/resources.h"
#include "meas_gyro/resources.h"
#include "meas_magn/resources.h"
#include "meas_imu/resources.h"
#include "meas_ecg/resources.h"
#include "meas_hr/resources.h"
#include "movesense_time/resources.h"
#include "system_energy/resources.h"
#include "movesense_info/resources.h"
#include "sbem-code/sbem_definitions.h"

const char *const IfchGattClient::LAUNCHABLE_NAME = "iFCHGatt";

// Custom iFCH service UUIDs used by host drivers
// UUID: 34802252-7185-4d5d-b431-630e7050e8f0
constexpr uint8_t SENSOR_DATASERVICE_UUID[] = {0xf0, 0xe8, 0x50, 0x70, 0x0e, 0x63, 0x31, 0xb4, 0x5d, 0x4d, 0x85, 0x71, 0x52, 0x22, 0x80, 0x34};
constexpr uint8_t COMMAND_CHAR_UUID[] = {0xf0, 0xe8, 0x50, 0x70, 0x0e, 0x63, 0x31, 0xb4, 0x5d, 0x4d, 0x85, 0x71, 0x01, 0x00, 0x80, 0x34};
constexpr uint16_t commandCharUUID16 = 0x0001;
constexpr uint8_t DATA_CHAR_UUID[] = {0xf0, 0xe8, 0x50, 0x70, 0x0e, 0x63, 0x31, 0xb4, 0x5d, 0x4d, 0x85, 0x71, 0x02, 0x00, 0x80, 0x34};
constexpr uint16_t dataCharUUID16 = 0x0002;
constexpr uint8_t RESPONSE_CHAR_UUID[] = {0xf0, 0xe8, 0x50, 0x70, 0x0e, 0x63, 0x31, 0xb4, 0x5d, 0x4d, 0x85, 0x71, 0x03, 0x00, 0x80, 0x34};
constexpr uint16_t responseCharUUID16 = 0x0003;
constexpr uint8_t LOG_CHAR_UUID[] = {0xf0, 0xe8, 0x50, 0x70, 0x0e, 0x63, 0x31, 0xb4, 0x5d, 0x4d, 0x85, 0x71, 0x04, 0x00, 0x80, 0x34};
constexpr uint16_t logCharUUID16 = 0x0004;

// Time between wake-up and going to power-off mode
#define AVAILABILITY_TIME 60000

// 24 hours in milliseconds
// After this delay, the device will shut down fully and lose RTC
#define POWER_OFF_TIMEOUT_MS (24 * 60 * 60 * 1000)

// LED blinking period in advertising mode
#define LED_BLINKING_PERIOD 5000

// To avoid losing Indicate messages, we need to wait a bit before sending the next one
#define INDICATE_DELAY 50
#define MAX_INDICATE_QUEUE_SIZE 16
#define INDICATE_TIMEOUT 2000 // 2 seconds

enum Commands
{
    HELLO = 0,
    SUBSCRIBE = 1,
    UNSUBSCRIBE = 2,
    FETCH_LOG = 3,
    CLEAR_LOGS = 4,
    SUB_LOG = 5,
    UNSUB_LOG = 6,
    START_LOG = 7,
    STOP_LOG = 8,
    LIST_LOGS = 9,
    GET_TIME = 10,
    RESET = 11,
    UNSUBSCRIBE_ALL = 12,
    GET_LOGGING_STATE = 13,
    GET_BATTERY = 14,
    SET_UTCTIME = 15,
    UNSUB_ALL_LOGS = 16,
    PAUSE_LOG = 17,
};

enum Responses
{
    COMMAND_RESULT = 1,
    DATA = 2,
    DATA_PART2 = 3, // In case the subscription data is larger than fits in the single BLE packet, continue with Part2 & 3
};

enum Status
{
    SUCCESS = 0x00,
    ERROR = 0x01,
};

enum Codes
{
    OK = 0xC8,                   // 200
    CREATED = 0xC9,              // 201
    ACCEPTED = 0xCA,             // 202
    BAD_REQUEST = 0x90,          // 400
    FORBIDDEN = 0x93,            // 403
    NOT_FOUND = 0x94,            // 404
    CONFLICT = 0x99,             // 409
    INTERNAL_ERROR = 0xF4,       // 500
    INSUFFICIENT_STORAGE = 0xFB, // 507
};

IfchGattClient::IfchGattClient() : ResourceClient(WBDEBUG_NAME(__FUNCTION__), WB_EXEC_CTX_APPLICATION),
                                   LaunchableModule(LAUNCHABLE_NAME, WB_EXEC_CTX_APPLICATION),
                                   mCommandCharResource(wb::ID_INVALID_RESOURCE),
                                   mDataCharResource(wb::ID_INVALID_RESOURCE),
                                   mResponseCharResource(wb::ID_INVALID_RESOURCE),
                                   mLogCharResource(wb::ID_INVALID_RESOURCE),
                                   mSensorSvcHandle(0),
                                   mCommandCharHandle(0),
                                   mDataCharHandle(0),
                                   mResponseCharHandle(0),
                                   mLogCharHandle(0),
                                   mLogIdToFetch(0),
                                   mLogFetchOffset(0),
                                   mLogFetchReference(0),
                                   mLogFetchDataSent(0),
                                   mLogListDataSent(0),
                                   mShutdownTimer(wb::ID_INVALID_TIMER),
                                   mIndicateTimer(wb::ID_INVALID_TIMER),
                                   mIndicateTimeoutTimer(wb::ID_INVALID_TIMER),
                                   mLowPowerOffTimer(wb::ID_INVALID_TIMER),
                                   mLogRotationTimer(wb::ID_INVALID_TIMER),
                                   mLeadsConnected(false),
                                   mDataLoggerState(WB_RES::DataLoggerStateValues::DATALOGGER_INVALID),
                                   mDataloggerTargetState(WB_RES::DataLoggerStateValues::DATALOGGER_INVALID),
                                   mDataloggerTransitionPending(false),
                                   mLogFetchInProgress(false),
                                   mLogListInProgress(false),
                                   mLogPaused(false),
                                   mRotationTimeRequestId(wb::ID_INVALID_REQUEST),
                                   mResumeRotationRequestId(wb::ID_INVALID_REQUEST),
                                   mLogRotationInterval(0),
                                   mCounter(0),
                                   mLogListReference(0),
                                   mLogListLastId(0),
                                   mDataloggerStateReference(0),
                                   mGetTimeReference(0),
                                   mSetUTCTimeReference(0),
                                   mGetInfoReference(0),
                                   mGetBatteryReference(0),
                                   mGetLoggingReference(0),
                                   mIsIndicating(false),
                                   mIsIndicateRetry(false),
                                   mPowerState(POWER_NORMAL)
{
}

IfchGattClient::~IfchGattClient()
{
}

// Launchable module lifecycle: initialize subscriptions, timers, and GATT resources
bool IfchGattClient::initModule()
{
    mModuleState = WB_RES::ModuleStateValues::INITIALIZED;
    return true;
}

void IfchGattClient::deinitModule()
{
    mModuleState = WB_RES::ModuleStateValues::UNINITIALIZED;
}

void IfchGattClient::resetInnerState()
{
    mPowerState = POWER_NORMAL;
    mLeadsConnected = false;

    // Reset datalogger state
    mDataLoggerState = WB_RES::DataLoggerStateValues::DATALOGGER_INVALID;
    mDataloggerTransitionPending = false;
    mLogFetchInProgress = false;
    mLogListInProgress = false;
    mLogPaused = false;
    mLogRotationInterval = 0;

    // Reset GATT indicate queue
    mIsIndicating = false;
    mIsIndicateRetry = false;
    mIndicateQueue = std::queue<IndicateRequest>();

    // Reset GATT references
    mLogFetchReference = 0;
    mLogListReference = 0;
    mDataloggerStateReference = 0;
    mGetTimeReference = 0;
    mSetUTCTimeReference = 0;
    mGetInfoReference = 0;
    mGetBatteryReference = 0;
    mGetLoggingReference = 0;

    // Reset log fetch state
    mLogIdToFetch = 0;
    mLogFetchOffset = 0;
    mLogListLastId = 0;
    mLogFetchDataSent = 0;
    mLogListDataSent = 0;

    // Clear subscriptions
    unsubscribeAllStreams();
    clearLogSubs();
}

bool IfchGattClient::startModule()
{
    mModuleState = WB_RES::ModuleStateValues::STARTED;

    resetInnerState();

    // Subscribe to leads detection
    asyncSubscribe(WB_RES::LOCAL::SYSTEM_STATES_STATEID(), AsyncRequestOptions::Empty, WB_RES::StateIdValues::CONNECTOR);

    setShutdownTimer();

    // Follow BLE connection status
    asyncSubscribe(WB_RES::LOCAL::COMM_BLE_PEERS());

    // Configure custom gatt service
    configGattSvc();

    // Blink the LED to indicate start-up
    asyncPut(WB_RES::LOCAL::UI_IND_VISUAL(), AsyncRequestOptions::Empty,
             WB_RES::VisualIndTypeValues::SHORT_VISUAL_INDICATION);

    return true;
}

void IfchGattClient::stopModule()
{
    // Stop LED timer
    stopTimer(mShutdownTimer);
    stopTimer(mIndicateTimer);
    stopTimer(mIndicateTimeoutTimer);
    stopTimer(mLogRotationTimer);
    stopTimer(mLowPowerOffTimer);

    mShutdownTimer = wb::ID_INVALID_TIMER;
    mIndicateTimer = wb::ID_INVALID_TIMER;
    mIndicateTimeoutTimer = wb::ID_INVALID_TIMER;
    mLogRotationTimer = wb::ID_INVALID_TIMER;
    mLowPowerOffTimer = wb::ID_INVALID_TIMER;

    // Unsubscribe lead state
    asyncUnsubscribe(WB_RES::LOCAL::SYSTEM_STATES_STATEID(), AsyncRequestOptions::Empty, WB_RES::StateIdValues::CONNECTOR);

    // Stop logging if needed
    asyncPut(WB_RES::LOCAL::MEM_DATALOGGER_STATE(),
             AsyncRequestOptions::Empty,
             WB_RES::DataLoggerStateValues::DATALOGGER_READY);

    resetInnerState();

    // Clean up GATT stuff
    asyncUnsubscribe(mCommandCharResource);
    asyncUnsubscribe(WB_RES::LOCAL::COMM_BLE_PEERS());

    releaseResource(mCommandCharResource);
    releaseResource(mDataCharResource);
    releaseResource(mResponseCharResource);
    releaseResource(mLogCharResource);

    mCommandCharResource = wb::ID_INVALID_RESOURCE;
    mDataCharResource = wb::ID_INVALID_RESOURCE;
    mResponseCharResource = wb::ID_INVALID_RESOURCE;
    mLogCharResource = wb::ID_INVALID_RESOURCE;

    mSensorSvcHandle = 0;
    mDataCharHandle = 0;
    mCommandCharHandle = 0;
    mResponseCharHandle = 0;
    mLogCharHandle = 0;

    mModuleState = WB_RES::ModuleStateValues::STOPPED;
}

void IfchGattClient::configGattSvc()
{
    WB_RES::GattSvc customGattSvc;
    WB_RES::GattChar characteristics[4];
    WB_RES::GattChar &commandChar = characteristics[0];
    WB_RES::GattChar &dataChar = characteristics[1];
    WB_RES::GattChar &responseChar = characteristics[2];
    WB_RES::GattChar &logChar = characteristics[3];

    // Define the CMD characteristics
    WB_RES::GattProperty commandCharProp = WB_RES::GattProperty::WRITE;
    WB_RES::GattProperty dataCharProp = WB_RES::GattProperty::NOTIFY;
    WB_RES::GattProperty responseCharProp = WB_RES::GattProperty::INDICATE;
    WB_RES::GattProperty logCharProp = WB_RES::GattProperty::NOTIFY;

    commandChar.props = wb::MakeArray<WB_RES::GattProperty>(&commandCharProp, 1);
    commandChar.uuid = wb::MakeArray<uint8_t>(reinterpret_cast<const uint8_t *>(&COMMAND_CHAR_UUID), sizeof(COMMAND_CHAR_UUID));

    dataChar.props = wb::MakeArray<WB_RES::GattProperty>(&dataCharProp, 1);
    dataChar.uuid = wb::MakeArray<uint8_t>(reinterpret_cast<const uint8_t *>(&DATA_CHAR_UUID), sizeof(DATA_CHAR_UUID));

    responseChar.props = wb::MakeArray<WB_RES::GattProperty>(&responseCharProp, 1);
    responseChar.uuid = wb::MakeArray<uint8_t>(reinterpret_cast<const uint8_t *>(&RESPONSE_CHAR_UUID), sizeof(RESPONSE_CHAR_UUID));

    logChar.props = wb::MakeArray<WB_RES::GattProperty>(&logCharProp, 1);
    logChar.uuid = wb::MakeArray<uint8_t>(reinterpret_cast<const uint8_t *>(&LOG_CHAR_UUID), sizeof(LOG_CHAR_UUID));

    // Combine chars to service
    customGattSvc.uuid = wb::MakeArray<uint8_t>(SENSOR_DATASERVICE_UUID, sizeof(SENSOR_DATASERVICE_UUID));
    customGattSvc.chars = wb::MakeArray<WB_RES::GattChar>(characteristics, 4);

    // Create custom service
    asyncPost(WB_RES::LOCAL::COMM_BLE_GATTSVC(), AsyncRequestOptions(NULL, 0, true), customGattSvc);
}
void IfchGattClient::asyncPutIndicate(wb::ResourceId resourceId, const AsyncRequestOptions &rOptions,
                                      const uint8_t *data, size_t length)
{
    if (length > PAYLOAD_SIZE)
    {
        DEBUGLOG("Error: Indicate data length %zu exceeds maximum %d", length, PAYLOAD_SIZE);
        return;
    }

    if (mIndicateQueue.size() >= MAX_INDICATE_QUEUE_SIZE)
    {
        DEBUGLOG("Indicate queue is full, dropping message");
        return;
    }

    IndicateRequest pIndicateRequest(resourceId, rOptions, data, length);

    mIndicateQueue.push(pIndicateRequest);

    // If not already indicating, start the queue
    if (!mIsIndicating)
    {
        putIndicate();
    }
}

void IfchGattClient::putIndicate()
{

    if (mIndicateQueue.empty())
    {
        mIsIndicating = false;

        return;
    }

    mIsIndicating = true;

    IndicateRequest pIndicateRequest = mIndicateQueue.front();

    WB_RES::Characteristic indicateCharVal;
    indicateCharVal.bytes = wb::MakeArray<uint8_t>(pIndicateRequest.data.data(), pIndicateRequest.data.size());

    asyncPut(pIndicateRequest.resourceId, pIndicateRequest.rOptions, indicateCharVal);

    // Start timeout timer
    if (mIndicateTimeoutTimer != wb::ID_INVALID_TIMER)
    {
        stopTimer(mIndicateTimeoutTimer);
    }
    mIndicateTimeoutTimer = startTimer(INDICATE_TIMEOUT, false);
}

void IfchGattClient::putNextIndicate()
{

    if (!mIndicateQueue.empty())
    {
        mIndicateQueue.pop();
    }

    // We are sending a new message, thus reset the retry flag
    mIsIndicateRetry = false;

    putIndicate();
}

IfchGattClient::DataSub *IfchGattClient::findDataSub(const wb::LocalResourceId localResourceId)
{
    for (size_t i = 0; i < MAX_DATASUB_COUNT; i++)
    {
        const DataSub &ds = mDataSubs[i];
        if (ds.resourceId.localResourceId == localResourceId)
            return &(mDataSubs[i]);
    }
    return nullptr;
}

IfchGattClient::DataSub *IfchGattClient::findDataSub(const wb::ResourceId resourceId)
{
    for (size_t i = 0; i < MAX_DATASUB_COUNT; i++)
    {
        const DataSub &ds = mDataSubs[i];
        if (ds.resourceId == resourceId)
            return &(mDataSubs[i]);
    }
    return nullptr;
}

IfchGattClient::DataSub *IfchGattClient::findDataSubByRef(const uint8_t clientReference)
{
    for (size_t i = 0; i < MAX_DATASUB_COUNT; i++)
    {
        const DataSub &ds = mDataSubs[i];
        if (ds.clientReference == clientReference)
            return &(mDataSubs[i]);
    }
    return nullptr;
}

IfchGattClient::DataSub *IfchGattClient::getFreeDataSubSlot()
{
    for (size_t i = 0; i < MAX_DATASUB_COUNT; i++)
    {
        const DataSub &ds = mDataSubs[i];
        if (ds.clientReference == 0 && ds.resourceId == wb::ID_INVALID_RESOURCE)
            return &(mDataSubs[i]);
    }
    return nullptr;
}

void IfchGattClient::handleIncomingCommand(const wb::Array<uint8> &commandData)
{
    // Command wire format: [cmd][reference][optional payload...].
    // Reference links async whiteboard operations back to BLE responses.
    if (commandData.size() < 2)
    {
        // Return an error message
        uint8_t respError[] = {Responses::COMMAND_RESULT, 0x00, Codes::BAD_REQUEST, Status::ERROR};
        asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), respError, sizeof(respError));
        return;
    }

    uint8_t cmd = commandData[0];
    uint8_t reference = commandData[1];
    const uint8_t *pData = commandData.size() > 2 ? &(commandData[2]) : nullptr;
    uint16_t dataLen = commandData.size() - 2;

    if (reference == 0)
    {
        DEBUGLOG("Error: reference == 0");

        // 403: forbidden
        uint8_t errorMsg[] = {Responses::COMMAND_RESULT, reference, Codes::FORBIDDEN, Status::ERROR};
        asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));
        return;
    }

    switch (cmd)
    {
    case Commands::HELLO:
    {
        DEBUGLOG("Commands::HELLO. reference: %d", reference);

        mGetInfoReference = reference;
        asyncGet(WB_RES::LOCAL::INFO(), AsyncRequestOptions::ForceAsync);

        return;
    }
    case Commands::SUBSCRIBE:
    {
        DEBUGLOG("Commands::SUBSCRIBE. reference: %d", reference);

        DataSub *pDataSub = findDataSubByRef(reference);
        if (pDataSub != nullptr)
        {
            DEBUGLOG("Existing datasub slot");
            // 403: forbidden
            uint8_t errorMsg[] = {Responses::COMMAND_RESULT, reference, Codes::FORBIDDEN, Status::ERROR};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));
            return;
        }

        pDataSub = getFreeDataSubSlot();

        if (!pDataSub)
        {
            DEBUGLOG("No free datasub slot");
            // 507: HTTP_CODE_INSUFFICIENT_STORAGE
            uint8_t errorMsg[] = {Responses::COMMAND_RESULT, reference, Codes::INSUFFICIENT_STORAGE, Status::ERROR};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));
            return;
        }

        // Reserve one local slot so stream notifications can be mapped back to client reference.
        DataSub &dataSub = *pDataSub;

        char pathBuffer[MAX_PATH_LEN];
        memset(pathBuffer, 0, sizeof(pathBuffer));

        if (dataLen >= sizeof(pathBuffer))
        {
            DEBUGLOG("Error: dataLen exceeds pathBuffer size");

            // 500: Internal server error
            uint8_t errorMsg[] = {Responses::COMMAND_RESULT, reference, Codes::INTERNAL_ERROR, Status::ERROR};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));

            return;
        }

        // Copy and null-terminate
        memcpy(pathBuffer, pData, dataLen);

        wb::Result result = getResource(pathBuffer, dataSub.resourceId);
        if (result >= 400)
        {
            uint8_t errorCode[2];
            errorCode[0] = result & 0xFF;
            errorCode[1] = (result >> 8) & 0xFF;
            uint8_t errorMsg[] = {Responses::COMMAND_RESULT, reference, errorCode[0], errorCode[1]};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));

            dataSub.clean();
            return;
        }

        dataSub.subStarted = true;
        dataSub.subCompleted = false;
        dataSub.clientReference = reference;

        asyncSubscribe(dataSub.resourceId, AsyncRequestOptions::ForceAsync);

        return;
    }
    case Commands::UNSUBSCRIBE:
    {
        DEBUGLOG("Commands::UNSUBSCRIBE. reference: %d", reference);

        // Store client reference to array and trigger subscribe
        DataSub *pDataSub = findDataSubByRef(reference);
        if (pDataSub != nullptr)
        {
            asyncUnsubscribe(pDataSub->resourceId);
            pDataSub->clean();

            uint8_t ackMsg[] = {Responses::COMMAND_RESULT, reference, Codes::OK, Status::SUCCESS};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), ackMsg, sizeof(ackMsg));
        }
        else
        {
            // 404: not found
            uint8_t errorMsg[] = {Responses::COMMAND_RESULT, reference, Codes::NOT_FOUND, Status::ERROR};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));
        }
        return;
    }
    case Commands::FETCH_LOG:
    {
        DEBUGLOG("Commands::FETCH_LOG. reference: %d", reference);

        if (pData == nullptr || (dataLen != sizeof(uint32_t) && dataLen != sizeof(uint32_t) + sizeof(uint32_t)))
        {
            // 400: Bad request
            uint8_t errorMsg[] = {Responses::COMMAND_RESULT, reference, Codes::BAD_REQUEST, Status::ERROR};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));
            return;
        }

        if (mLogFetchReference != 0 || mLogFetchInProgress || mLogListInProgress)
        {
            // 409: Conflict, listing or fetching is already in progress
            uint8_t errorMsg[] = {Responses::COMMAND_RESULT, reference, Codes::CONFLICT, Status::ERROR};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));
            return;
        }

        memcpy(&mLogIdToFetch, pData, sizeof(uint32_t));

        // If the commands contains an offset, start from there
        uint32_t startOffset = 0;
        // bool hasOffset = false;
        if (dataLen == sizeof(uint32_t) + sizeof(uint32_t))
        {
            // TODO offset does not seem to work? Maybe in a later update
            uint8_t errorMsg[] = {Responses::COMMAND_RESULT, reference, Codes::FORBIDDEN, Status::ERROR};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));
            return;

            // memcpy(&startOffset, pData + sizeof(uint32_t), sizeof(uint32_t));
            // hasOffset = true;
        }

        mLogFetchInProgress = true;
        mLogFetchReference = reference;

        // // If fetching with offset, use the GET method
        // if (hasOffset)
        // {

        // Use the "old" API for fetching the log (GET)
        mLogFetchDataSent = 0;
        mLogFetchOffset = startOffset;
        asyncGet(WB_RES::LOCAL::MEM_LOGBOOK_BYID_LOGID_DATA(), AsyncRequestOptions::ForceAsync, mLogIdToFetch, startOffset);

        // }
        // else
        // {
        //     // If fetching without offset, use the SUBSCRIBE method
        //     asyncSubscribe(WB_RES::LOCAL::MEM_LOGBOOK_BYID_LOGID_DATA(), AsyncRequestOptions::ForceAsync, mLogIdToFetch);
        // }
        return;
    }

    case Commands::CLEAR_LOGS:
    {
        DEBUGLOG("Commands::CLEAR_LOGS. reference: %d", reference);

        // Cannot clear logs if logging or fetching or listing
        if (mDataloggerTransitionPending || mDataLoggerState == WB_RES::DataLoggerStateValues::DATALOGGER_LOGGING || mLogFetchInProgress || mLogListInProgress)
        {
            // 409: Conflict
            uint8_t errorMsg[] = {Responses::COMMAND_RESULT, reference, Codes::CONFLICT, Status::ERROR};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));
            return;
        }

        // Clear logbook entries
        wb::Result result = asyncDelete(WB_RES::LOCAL::MEM_LOGBOOK_ENTRIES());

        if (result >= 400)
        {
            uint8_t errorCode[2];
            errorCode[0] = result & 0xFF;
            errorCode[1] = (result >> 8) & 0xFF;
            uint8_t errorMsg[] = {Responses::COMMAND_RESULT, reference, errorCode[0], errorCode[1]};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));
            return;
        }

        // Send OK response
        uint8_t ackMsg[] = {Responses::COMMAND_RESULT, reference, Codes::OK, Status::SUCCESS};
        asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), ackMsg, sizeof(ackMsg));
        return;
    }
    case Commands::SUB_LOG:
    {
        DEBUGLOG("Commands::SUB_LOG. reference: %d", reference);

        LogSub *pLogSub = findLogSubByRef(reference);
        if (pLogSub != nullptr)
        {
            DEBUGLOG("Existing logsub slot");
            // 403: forbidden
            uint8_t errorMsg[] = {Responses::COMMAND_RESULT, reference, Codes::FORBIDDEN, Status::ERROR};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));
            return;
        }

        pLogSub = getFreeLogSubSlot();
        if (!pLogSub)
        {
            DEBUGLOG("No free logsub slot");
            // 507: HTTP_CODE_INSUFFICIENT_STORAGE
            uint8_t errorMsg[] = {Responses::COMMAND_RESULT, reference, Codes::INSUFFICIENT_STORAGE, Status::ERROR};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));
            return;
        }

        // Store client reference to array
        LogSub &logSub = *pLogSub;

        if (dataLen >= sizeof(logSub.path))
        {
            DEBUGLOG("Error: dataLen exceeds pathBuffer size");

            // 500: Internal server error
            uint8_t errorMsg[] = {Responses::COMMAND_RESULT, reference, Codes::INTERNAL_ERROR, Status::ERROR};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));

            return;
        }

        // Copy and null-terminate
        memset(logSub.path, 0, sizeof(logSub.path));
        memcpy(logSub.path, pData, dataLen);

        wb::ResourceId resourceId;

        wb::Result result = getResource(logSub.path, resourceId);
        if (result >= 400)
        {
            uint8_t errorCode[2];
            errorCode[0] = result & 0xFF;
            errorCode[1] = (result >> 8) & 0xFF;
            uint8_t errorMsg[] = {Responses::COMMAND_RESULT, reference, errorCode[0], errorCode[1]};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));

            logSub.clean();
            return;
        }

        logSub.clientReference = reference;

        uint8_t ackMsg[] = {Responses::COMMAND_RESULT, reference, Codes::OK, Status::SUCCESS};
        asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), ackMsg, sizeof(ackMsg));

        return;
    }
    case Commands::UNSUB_LOG:
    {
        DEBUGLOG("Commands::UNSUB_LOG. reference: %d", reference);

        LogSub *pLogSub = findLogSubByRef(reference);
        if (pLogSub != nullptr)
        {
            pLogSub->clean();

            uint8_t ackMsg[] = {Responses::COMMAND_RESULT, reference, Codes::OK, Status::SUCCESS};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), ackMsg, sizeof(ackMsg));
        }
        else
        {
            // 404: not found
            uint8_t errorMsg[] = {Responses::COMMAND_RESULT, reference, Codes::NOT_FOUND, Status::ERROR};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));
        }
        return;
    }
    case Commands::START_LOG:
    {
        DEBUGLOG("Commands::START_LOG. reference: %d", reference);

        if (pData != nullptr && dataLen != sizeof(uint16_t))
        {
            // 400: Bad request
            uint8_t errorMsg[] = {Responses::COMMAND_RESULT, reference, Codes::BAD_REQUEST, Status::ERROR};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));
            return;
        }

        WB_RES::DataLoggerConfig ldConfig;
        WB_RES::DataEntry entries[MAX_LOGSUB_COUNT];
        size_t count = 0;
        for (size_t i = 0; i < MAX_LOGSUB_COUNT; i++)
        {
            DEBUGLOG("ref: %d, resource: %u, path: %s", mLogSubs[i].clientReference, mLogSubs[i].path);

            if (mLogSubs[i].clientReference != 0 &&
                strnlen(mLogSubs[i].path, sizeof(mLogSubs[i].path)) > 0)
            {
                DEBUGLOG("Add path to config: %s", mLogSubs[i].path);
                entries[count++].path = mLogSubs[i].path;
            }
        }

        // No logs subscribed
        if (count == 0)
        {
            // 403: forbidden
            uint8_t respError[] = {Responses::COMMAND_RESULT, reference, Codes::FORBIDDEN, Status::ERROR};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), respError, sizeof(respError));

            // We return here to avoid starting logging with no subscriptions
            return;
        }

        if (mDataloggerTransitionPending || mDataLoggerState == WB_RES::DataLoggerStateValues::DATALOGGER_LOGGING || mLogFetchInProgress || mLogListInProgress)
        {
            // 409: Conflict
            uint8_t errorMsg[] = {Responses::COMMAND_RESULT, reference, Codes::CONFLICT, Status::ERROR};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));
            return;
        }

        // Set new config
        ldConfig.dataEntries.dataEntry = wb::MakeArray<WB_RES::DataEntry>(entries, count);
        asyncPut(WB_RES::LOCAL::MEM_DATALOGGER_CONFIG(), AsyncRequestOptions::Empty, ldConfig);

        mDataloggerTargetState = WB_RES::DataLoggerStateValues::DATALOGGER_LOGGING;
        mDataloggerStateReference = reference;
        mDataloggerTransitionPending = true;
        mLogPaused = false;

        mLogRotationInterval = 0;
        if (pData != nullptr)
        {
            uint16_t rotationInterval = 0;
            memcpy(&rotationInterval, pData, sizeof(uint16_t));

            // Convert minutes to milliseconds
            mLogRotationInterval = (uint32_t)rotationInterval * 60 * 1000;
        }

        // Start Logging
        asyncPut(WB_RES::LOCAL::MEM_DATALOGGER_STATE(), AsyncRequestOptions::Empty, WB_RES::DataLoggerStateValues::DATALOGGER_LOGGING);

        return;
    }
    case Commands::STOP_LOG:
    {
        DEBUGLOG("Commands::STOP_LOG. reference: %d", reference);

        if (mDataloggerTransitionPending)
        {
            DEBUGLOG("Datalogger transition already pending");
            uint8_t errorMsg[] = {Responses::COMMAND_RESULT, reference, Codes::CONFLICT, Status::ERROR};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));
            return;
        }

        mLogPaused = false;

        if (mDataLoggerState != WB_RES::DataLoggerStateValues::DATALOGGER_LOGGING)
        {
            // There is already no logging in progress, so we can return immediately
            // 202: Accepted
            uint8_t rspMsg[] = {Responses::COMMAND_RESULT, reference, Codes::ACCEPTED, Status::SUCCESS};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), rspMsg, sizeof(rspMsg));
            return;
        }

        mDataloggerTargetState = WB_RES::DataLoggerStateValues::DATALOGGER_READY;
        mDataloggerStateReference = reference;
        mDataloggerTransitionPending = true;

        // Stop logging
        asyncPut(WB_RES::LOCAL::MEM_DATALOGGER_STATE(),
                 AsyncRequestOptions::Empty,
                 WB_RES::DataLoggerStateValues::DATALOGGER_READY);

        return;
    }
    case Commands::PAUSE_LOG:
    {
        DEBUGLOG("Commands::PAUSE_LOG. reference: %d", reference);

        if (pData != nullptr && dataLen != sizeof(uint16_t))
        {
            // 400: Bad request
            uint8_t errorMsg[] = {Responses::COMMAND_RESULT, reference, Codes::BAD_REQUEST, Status::ERROR};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));
            return;
        }

        if (mDataloggerTransitionPending)
        {
            DEBUGLOG("Datalogger transition already pending");
            uint8_t errorMsg[] = {Responses::COMMAND_RESULT, reference, Codes::CONFLICT, Status::ERROR};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));
            return;
        }

        // Check that there is something to subscribe to when resuming
        size_t count = 0;
        for (size_t i = 0; i < MAX_LOGSUB_COUNT; i++)
        {
            if (mLogSubs[i].clientReference != 0 &&
                strnlen(mLogSubs[i].path, sizeof(mLogSubs[i].path)) > 0)
            {
                count++;
            }
        }

        if (count == 0)
        {
            // 403: forbidden
            uint8_t respError[] = {Responses::COMMAND_RESULT, reference, Codes::FORBIDDEN, Status::ERROR};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), respError, sizeof(respError));

            // We return here to avoid pausing logging with no subscriptions
            return;
        }

        if (pData != nullptr)
        {
            uint16_t rotationInterval = 0;
            memcpy(&rotationInterval, pData, sizeof(uint16_t));

            // Convert minutes to milliseconds
            mLogRotationInterval = (uint32_t)rotationInterval * 60 * 1000;
        }

        mLogPaused = true;

        if (mDataLoggerState != WB_RES::DataLoggerStateValues::DATALOGGER_LOGGING)
        {
            // There is already no logging in progress, so we can return immediately
            // 202: Accepted
            uint8_t rspMsg[] = {Responses::COMMAND_RESULT, reference, Codes::ACCEPTED, Status::SUCCESS};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), rspMsg, sizeof(rspMsg));
            return;
        }

        mDataloggerTargetState = WB_RES::DataLoggerStateValues::DATALOGGER_READY;
        mDataloggerStateReference = reference;
        mDataloggerTransitionPending = true;

        // Stop logging
        asyncPut(WB_RES::LOCAL::MEM_DATALOGGER_STATE(),
                 AsyncRequestOptions::Empty,
                 WB_RES::DataLoggerStateValues::DATALOGGER_READY);

        return;
    }
    case Commands::LIST_LOGS:
    {
        DEBUGLOG("Commands::LIST_LOGS. reference: %d", reference);

        if (mLogFetchInProgress || mLogListInProgress)
        {
            // 409: Conflict, listing or fetching is already in progress
            uint8_t errorMsg[] = {Responses::COMMAND_RESULT, reference, Codes::CONFLICT, Status::ERROR};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));
            return;
        }

        mLogListInProgress = true;
        mLogListReference = reference;
        mLogListLastId = 0;
        mLogListDataSent = 0;

        // Get logbook entries
        const wb::Result result = asyncGet(WB_RES::LOCAL::MEM_LOGBOOK_ENTRIES(), AsyncRequestOptions::ForceAsync);
        if (!wb::RETURN_OK(result))
        {
            finishLogList(result >= 400 ? result : wb::HTTP_CODE_INTERNAL_SERVER_ERROR);
        }
        return;
    }
    case Commands::GET_TIME:
    {
        DEBUGLOG("Commands::GET_TIME. reference: %d", reference);

        // Get current time
        mGetTimeReference = reference;
        asyncGet(WB_RES::LOCAL::TIME_DETAILED(), AsyncRequestOptions::ForceAsync);

        return;
    }
    case Commands::RESET:
    {
        DEBUGLOG("Commands::RESET. reference: %d", reference);

        // Cannot reset if logging (bug) or fetching
        if (mDataloggerTransitionPending || mDataLoggerState == WB_RES::DataLoggerStateValues::DATALOGGER_LOGGING || mLogFetchInProgress || mLogListInProgress)
        {
            // 409: Conflict
            uint8_t errorMsg[] = {Responses::COMMAND_RESULT, reference, Codes::CONFLICT, Status::ERROR};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));
            return;
        }

        // Clear all subscriptions
        unsubscribeAllStreams();

        // Clear log subscriptions
        clearLogSubs();

        // Clear logbook entries
        wb::Result result = asyncDelete(WB_RES::LOCAL::MEM_LOGBOOK_ENTRIES());
        if (result >= 400)
        {
            uint8_t errorCode[2];
            errorCode[0] = result & 0xFF;
            errorCode[1] = (result >> 8) & 0xFF;
            uint8_t errorMsg[] = {Responses::COMMAND_RESULT, reference, errorCode[0], errorCode[1]};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));
            return;
        }

        // Send OK response
        uint8_t ackMsg[] = {Responses::COMMAND_RESULT, reference, Codes::OK, Status::SUCCESS};
        asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), ackMsg, sizeof(ackMsg));

        return;
    }
    case Commands::UNSUBSCRIBE_ALL:
    {
        DEBUGLOG("Commands::UNSUBSCRIBE_ALL. reference: %d", reference);

        // Clear all subscriptions
        unsubscribeAllStreams();

        // Send OK response
        uint8_t ackMsg[] = {Responses::COMMAND_RESULT, reference, Codes::OK, Status::SUCCESS};
        asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), ackMsg, sizeof(ackMsg));

        return;
    }
    case Commands::UNSUB_ALL_LOGS:
    {
        DEBUGLOG("Commands::UNSUB_ALL_LOGS. reference: %d", reference);

        // Clear all log subscriptions
        clearLogSubs();

        // Send OK response
        uint8_t ackMsg[] = {Responses::COMMAND_RESULT, reference, Codes::OK, Status::SUCCESS};
        asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), ackMsg, sizeof(ackMsg));

        return;
    }
    case Commands::GET_LOGGING_STATE:
    {
        DEBUGLOG("Commands::GET_LOGGING_STATE. reference: %d", reference);

        // If a transition is pending, refuse the request
        if (mDataloggerTransitionPending)
        {
            uint8_t errMsg[] = {Responses::COMMAND_RESULT, reference, Codes::CONFLICT, Status::ERROR};

            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errMsg, sizeof(errMsg));
            return;
        }

        mGetLoggingReference = reference;
        asyncGet(WB_RES::LOCAL::MEM_DATALOGGER_STATE(), AsyncRequestOptions::ForceAsync);

        return;
    }
    case Commands::GET_BATTERY:
    {
        DEBUGLOG("Commands::GET_BATTERY. reference: %d", reference);

        // Get current time
        mGetBatteryReference = reference;
        asyncGet(WB_RES::LOCAL::SYSTEM_ENERGY_LEVEL(), AsyncRequestOptions::ForceAsync);

        return;
    }
    case Commands::SET_UTCTIME:
    {
        DEBUGLOG("Commands::SET_UTCTIME. reference: %d", reference);

        // Validate input data length (int64_t = 8 bytes)
        if (pData == nullptr || dataLen != sizeof(int64_t))
        {
            // Return 400 Bad Request error
            uint8_t respError[] = {Responses::COMMAND_RESULT, reference, Codes::BAD_REQUEST, Status::ERROR};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), respError, sizeof(respError));
            return;
        }

        // Extract time value from client data
        int64_t timeValue = 0;
        memcpy(&timeValue, pData, sizeof(int64_t));

        // Store client reference for response handling
        mSetUTCTimeReference = reference;

        // Set the time using whiteboard
        asyncPut(WB_RES::LOCAL::TIME(), AsyncRequestOptions::Empty, timeValue);

        return;
    }
    default:
    {
        // Return an error message
        uint8_t respError[] = {Responses::COMMAND_RESULT, reference, Codes::BAD_REQUEST, Status::ERROR};
        asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), respError, sizeof(respError));

        return;
    }
    }
}

void IfchGattClient::onGetResult(wb::RequestId requestId,
                                 wb::ResourceId resourceId,
                                 wb::Result resultCode,
                                 const wb::Value &rResultData)
{
    DEBUGLOG("IfchGattClient::onGetResult");
    switch (resourceId.localResourceId)
    {
    case WB_RES::LOCAL::INFO::LID:
    {
        // Hello response

        if (mGetInfoReference == 0)
        {
            return;
        }

        if (resultCode >= 400)
        {
            DEBUGLOG("Error fetching info: %d", resultCode);

            uint8_t errorCode[2];
            errorCode[0] = resultCode & 0xFF;
            errorCode[1] = (resultCode >> 8) & 0xFF;
            uint8_t errorMsg[] = {Responses::COMMAND_RESULT, mGetInfoReference, errorCode[0], errorCode[1]};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));

            mGetInfoReference = 0;
            return;
        }

        const WB_RES::DeviceInfo &deviceInfo = rResultData.convertTo<WB_RES::DeviceInfo>();

        // Create a buffer to build the hello response
        std::vector<uint8_t> helloResponse;
        helloResponse.push_back(Responses::COMMAND_RESULT);
        helloResponse.push_back(mGetInfoReference);
        helloResponse.push_back(Codes::OK);
        helloResponse.push_back(Status::SUCCESS);
        helloResponse.push_back(1);

        // Add serial
        const char *serial = deviceInfo.serial;
        helloResponse.insert(helloResponse.end(), serial, serial + strlen(serial));
        helloResponse.push_back(0);

        // Add device
        const char *device = deviceInfo.productName;
        helloResponse.insert(helloResponse.end(), device, device + strlen(device));

        const char *variant = deviceInfo.variant;
        helloResponse.insert(helloResponse.end(), variant, variant + strlen(variant));
        helloResponse.push_back(0);

        const char *address = "00:00:00:00:00:00";
        // The address is in the "address" field of the array element with "name"=="BLE"
        if (deviceInfo.addressInfo.hasValue())
        {
            const auto &addressInfoArray = deviceInfo.addressInfo.getValue();
            for (size_t i = 0; i < addressInfoArray.size(); i++)
            {
                if (strcmp(addressInfoArray[i].name, "BLE") == 0)
                {
                    address = addressInfoArray[i].address;
                    break;
                }
            }
        }
        helloResponse.insert(helloResponse.end(), address, address + strlen(address));
        helloResponse.push_back(0);

        // Add app name
        helloResponse.insert(helloResponse.end(), g_appInfo_name, g_appInfo_name + strlen(g_appInfo_name));

        // Add lib version
        helloResponse.push_back('/');
        const char *sw = deviceInfo.sw;
        helloResponse.insert(helloResponse.end(), sw, sw + strlen(sw));
        helloResponse.push_back(0);

        // Add software version
        helloResponse.insert(helloResponse.end(), g_appInfo_version, g_appInfo_version + strlen(g_appInfo_version));
        helloResponse.push_back(0);

        asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true),
                         helloResponse.data(), helloResponse.size());

        mGetInfoReference = 0;
        break;
    }
    case WB_RES::LOCAL::COMM_BLE_GATTSVC_SVCHANDLE::LID:
    {
        // This code finalizes the service setup (triggered by code in onPostResult)
        const WB_RES::GattSvc &svc = rResultData.convertTo<const WB_RES::GattSvc &>();
        for (size_t i = 0; i < svc.chars.size(); i++)
        {
            // Find out characteristic handles and store them for later use
            const WB_RES::GattChar &c = svc.chars[i];
            // Extract 16 bit sub-uuid from full 128bit uuid
            DEBUGLOG("c.uuid.size(): %u", c.uuid.size());
            uint16_t uuid16 = *reinterpret_cast<const uint16_t *>(&(c.uuid[12]));

            DEBUGLOG("char[%u] uuid16: 0x%04X", i, uuid16);

            if (uuid16 == dataCharUUID16)
                mDataCharHandle = c.handle.hasValue() ? c.handle.getValue() : 0;
            else if (uuid16 == commandCharUUID16)
                mCommandCharHandle = c.handle.hasValue() ? c.handle.getValue() : 0;
            else if (uuid16 == responseCharUUID16)
                mResponseCharHandle = c.handle.hasValue() ? c.handle.getValue() : 0;
            else if (uuid16 == logCharUUID16)
                mLogCharHandle = c.handle.hasValue() ? c.handle.getValue() : 0;
        }

        if (!mCommandCharHandle || !mDataCharHandle || !mResponseCharHandle || !mLogCharHandle)
        {
            DEBUGLOG("ERROR: Not all chars were configured!");
            return;
        }

        char pathBuffer[32] = {'\0'};
        snprintf(pathBuffer, sizeof(pathBuffer), "/Comm/Ble/GattSvc/%d/%d", mSensorSvcHandle, mCommandCharHandle);
        getResource(pathBuffer, mCommandCharResource);
        snprintf(pathBuffer, sizeof(pathBuffer), "/Comm/Ble/GattSvc/%d/%d", mSensorSvcHandle, mDataCharHandle);
        getResource(pathBuffer, mDataCharResource);
        snprintf(pathBuffer, sizeof(pathBuffer), "/Comm/Ble/GattSvc/%d/%d", mSensorSvcHandle, mResponseCharHandle);
        getResource(pathBuffer, mResponseCharResource);
        snprintf(pathBuffer, sizeof(pathBuffer), "/Comm/Ble/GattSvc/%d/%d", mSensorSvcHandle, mLogCharHandle);
        getResource(pathBuffer, mLogCharResource);

        // Force subscriptions asynchronously to save stack (will have stack overflow if not)
        // Subscribe to listen to intervalChar notifications (someone writes new value to intervalChar)
        asyncSubscribe(mCommandCharResource, AsyncRequestOptions(NULL, 0, true));

        break;
    }

    case WB_RES::LOCAL::MEM_LOGBOOK_BYID_LOGID_DATA::LID:
    {
        // TODO this would leave the logbook in an invalid state
        // if (mLogFetchReference == 0)
        // {
        // Current library requires to follow up on HTTP_CODE_CONTINUE
        // until the log is fully read
        // This breaks the chain prematurely if the client disconnects while
        // fetching a log. If a request is then made to list the logs, the
        // device will crash
        // Uncomment when this will be fixed in the core lib
        //     return;
        // }

        if (resultCode >= 400)
        {
            // Only send a message if the client is still connected
            if (mLogFetchReference != 0)
            {
                uint8_t errorCode[2];
                errorCode[0] = resultCode & 0xFF;
                errorCode[1] = (resultCode >> 8) & 0xFF;
                uint8_t errorMsg[] = {Responses::COMMAND_RESULT, mLogFetchReference, errorCode[0], errorCode[1]};
                asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));
            }

            mLogFetchReference = 0;
            mLogFetchInProgress = false;
            mLogIdToFetch = 0;
            mLogFetchOffset = 0;
            mLogFetchDataSent = 0;

            return;
        }

        // Only send data if the client is still connected
        if (mLogFetchReference != 0)
        {
            const auto &stream = rResultData.convertTo<const wb::ByteStream &>();
            DEBUGLOG("MEM_LOGBOOK_BYID_LOGID_DATA. resultCode: %d", resultCode);

            DEBUGLOG("Sending from get. size: %d", stream.length());

            if (stream.length() > 0)
            {
                handleSendingLogbookData(stream.data, stream.length());
            }
        }

        if (resultCode == wb::HTTP_CODE_CONTINUE)
        {
            // Do another GET request to get the next bytes (needs to be async)
            asyncGet(WB_RES::LOCAL::MEM_LOGBOOK_BYID_LOGID_DATA(), AsyncRequestOptions::ForceAsync, mLogIdToFetch);
        }
        if (resultCode == wb::HTTP_CODE_OK)
        {
            if (mLogFetchReference != 0)
            {
                DEBUGLOG("Fetching log complete. sending end marker.");
                // Send end marker (offset and no bytes)
                handleSendingLogbookData(nullptr, 0);

                // Send OK response with total number of packets sent
                uint8_t ackMsg[8];
                ackMsg[0] = Responses::COMMAND_RESULT;
                ackMsg[1] = mLogFetchReference;
                ackMsg[2] = Codes::OK;
                ackMsg[3] = Status::SUCCESS;
                memcpy(&ackMsg[4], &mLogFetchDataSent, sizeof(mLogFetchDataSent));

                asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), ackMsg, sizeof(ackMsg));
            }

            // Mark "no current log"
            mLogIdToFetch = 0;
            mLogFetchOffset = 0;
            mLogFetchReference = 0;
            mLogFetchDataSent = 0;
            mLogFetchInProgress = false;
        }
        break;
    }
    case WB_RES::LOCAL::MEM_DATALOGGER_STATE::LID:
    {
        // Save the datalogger state
        WB_RES::DataLoggerState dlState = rResultData.convertTo<WB_RES::DataLoggerState>();
        mDataLoggerState = dlState;

        if (mGetLoggingReference == 0)
        {
            return;
        }

        if (resultCode >= 400)
        {
            DEBUGLOG("Error fetching datalogger state: %d", resultCode);

            uint8_t errorCode[2];
            errorCode[0] = resultCode & 0xFF;
            errorCode[1] = (resultCode >> 8) & 0xFF;
            uint8_t errorMsg[] = {Responses::COMMAND_RESULT, mGetLoggingReference, errorCode[0], errorCode[1]};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));
        }
        else
        {
            uint8_t stateMsg[5];
            stateMsg[0] = Responses::COMMAND_RESULT;
            stateMsg[1] = mGetLoggingReference;
            stateMsg[2] = Codes::OK;
            stateMsg[3] = Status::SUCCESS;

            stateMsg[4] = (uint8_t)mDataLoggerState;

            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), stateMsg, sizeof(stateMsg));
        }

        mGetLoggingReference = 0;
        return;
    }
    case WB_RES::LOCAL::MEM_LOGBOOK_ENTRIES::LID:
    {

        if (resultCode != wb::HTTP_CODE_CONTINUE && resultCode != wb::HTTP_CODE_OK)
        {
            DEBUGLOG("Unexpected log listing result: %d", resultCode);
            finishLogList(resultCode >= 400 ? resultCode : wb::HTTP_CODE_INTERNAL_SERVER_ERROR);
            return;
        }

        const auto &logEntries = rResultData.convertTo<const WB_RES::LogEntries &>();
        if (logEntries.elements.size() > 0)
        {
            mLogListLastId = logEntries.elements[logEntries.elements.size() - 1].id;
        }

        if (mLogListReference != 0)
        {
            uint8_t logIdsMsg[146]; // 2 bytes for header + 12 bytes per log entry (uint32 logId + uint64 logSize)
            size_t writePos = 0;

            logIdsMsg[writePos++] = Responses::DATA;
            logIdsMsg[writePos++] = mLogListReference;

            for (size_t i = 0; i < logEntries.elements.size(); i++)
            {

                // If there is no more space to write the next log ID, send the current buffer and start a new one
                if (writePos + 12 > sizeof(logIdsMsg))
                {
                    WB_RES::Characteristic logCharValue;
                    logCharValue.bytes = wb::MakeArray<uint8_t>(logIdsMsg, writePos);
                    asyncPut(mLogCharResource, AsyncRequestOptions(NULL, 0, true), logCharValue);
                    mLogListDataSent += 1;
                    writePos = 2; // Reset write position, keep header for next packet
                }

                uint32_t logId = logEntries.elements[i].id;

                uint64_t logSize = 0;
                if (logEntries.elements[i].size.hasValue())
                {
                    logSize = logEntries.elements[i].size.getValue();
                }

                memcpy(&logIdsMsg[writePos], &logId, sizeof(logId));
                writePos += sizeof(logId);

                memcpy(&logIdsMsg[writePos], &logSize, sizeof(logSize));
                writePos += sizeof(logSize);
            }

            if (writePos > 2)
            {
                WB_RES::Characteristic logCharValue;
                logCharValue.bytes = wb::MakeArray<uint8_t>(logIdsMsg, writePos);
                asyncPut(mLogCharResource, AsyncRequestOptions(NULL, 0, true), logCharValue);
                mLogListDataSent += 1;
            }
        }

        // Keep fetching log entries until HTTP_CODE_OK
        if (resultCode == wb::HTTP_CODE_CONTINUE)
        {
            const wb::Result result = asyncGet(WB_RES::LOCAL::MEM_LOGBOOK_ENTRIES(), AsyncRequestOptions::ForceAsync, mLogListLastId);
            if (!wb::RETURN_OK(result))
            {
                finishLogList(result >= 400 ? result : wb::HTTP_CODE_INTERNAL_SERVER_ERROR);
            }
        }

        else if (resultCode == wb::HTTP_CODE_OK)
        {
            if (mLogListReference != 0)
            {
                // Send an end marker (empty packet)
                uint8_t logIdsMsg[2]; // 2 bytes for header
                size_t writePos = 0;
                logIdsMsg[writePos++] = Responses::DATA;
                logIdsMsg[writePos++] = mLogListReference;

                WB_RES::Characteristic logCharValue;
                logCharValue.bytes = wb::MakeArray<uint8_t>(logIdsMsg, writePos);
                asyncPut(mLogCharResource, AsyncRequestOptions(NULL, 0, true), logCharValue);
                mLogListDataSent += 1;

                // Send OK response with total packets sent
                uint8_t ackMsg[8];
                ackMsg[0] = Responses::COMMAND_RESULT;
                ackMsg[1] = mLogListReference;
                ackMsg[2] = Codes::OK;
                ackMsg[3] = Status::SUCCESS;
                memcpy(&ackMsg[4], &mLogListDataSent, sizeof(mLogListDataSent));
                asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), ackMsg, sizeof(ackMsg));
            }

            finishLogList(resultCode);
        }
        break;
    }

    case WB_RES::LOCAL::TIME_DETAILED::LID:
    {
        if (mGetTimeReference == 0)
        {
            return;
        }

        if (resultCode >= 400)
        {
            DEBUGLOG("Error fetching time: %d", resultCode);

            uint8_t errorCode[2];
            errorCode[0] = resultCode & 0xFF;
            errorCode[1] = (resultCode >> 8) & 0xFF;
            uint8_t errorMsg[] = {Responses::COMMAND_RESULT, mGetTimeReference, errorCode[0], errorCode[1]};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));

            mGetTimeReference = 0;
            return;
        }

        const auto &time = rResultData.convertTo<const WB_RES::DetailedTime &>();

        uint8_t timeMsg[16];

        timeMsg[0] = Responses::COMMAND_RESULT;
        timeMsg[1] = mGetTimeReference;
        timeMsg[2] = Codes::OK;
        timeMsg[3] = Status::SUCCESS;

        uint32_t relTime = time.relativeTime;
        memcpy(&timeMsg[4], &relTime, 4);

        int64_t utcTime = time.utcTime;
        memcpy(&timeMsg[8], &utcTime, 8);

        asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), timeMsg, sizeof(timeMsg));

        mGetTimeReference = 0;
        break;
    }
    case WB_RES::LOCAL::SYSTEM_ENERGY_LEVEL::LID:
    {
        if (mGetBatteryReference == 0)
        {
            return;
        }

        if (resultCode >= 400)
        {
            DEBUGLOG("Error fetching battery: %d", resultCode);

            uint8_t errorCode[2];
            errorCode[0] = resultCode & 0xFF;
            errorCode[1] = (resultCode >> 8) & 0xFF;
            uint8_t errorMsg[] = {Responses::COMMAND_RESULT, mGetBatteryReference, errorCode[0], errorCode[1]};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));

            mGetBatteryReference = 0;
            return;
        }

        const uint8_t &battery = rResultData.convertTo<const uint8_t &>();

        uint8_t responseMsg[5];

        responseMsg[0] = Responses::COMMAND_RESULT;
        responseMsg[1] = mGetBatteryReference;
        responseMsg[2] = Codes::OK;
        responseMsg[3] = Status::SUCCESS;

        memcpy(&responseMsg[4], &battery, 1);

        asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), responseMsg, sizeof(responseMsg));

        mGetBatteryReference = 0;
        break;
    }
    }
}

/** @see whiteboard::ResourceClient::onSubscribeResult */
void IfchGattClient::onSubscribeResult(wb::RequestId requestId,
                                       wb::ResourceId resourceId,
                                       wb::Result resultCode,
                                       const wb::Value &rResultData)
{
    DEBUGLOG("onSubscribeResult() resourceId: %u, resultCode: %d", resourceId, resultCode);

    if (requestId == mRotationTimeRequestId)
    {
        if (resultCode >= 400)
        {
            DEBUGLOG("Rotation time subscription failed: %d", resultCode);
        }
        else
        {
            wb::Result result = asyncUnsubscribe(WB_RES::LOCAL::TIME_DETAILED(),
                                                 AsyncRequestOptions(&mRotationTimeRequestId, 0, true));
            if (result >= 400)
            {
                DEBUGLOG("Failed to request rotation time unsubscription: %d", result);
            }
        }
        return;
    }

    switch (resourceId.localResourceId)
    {
    case WB_RES::LOCAL::COMM_BLE_PEERS::LID:
    {
        DEBUGLOG("OnSubscribeResult: WB_RES::LOCAL::COMM_BLE_PEERS: %d", resultCode);
        break;
    }
    case WB_RES::LOCAL::COMM_BLE_GATTSVC_SVCHANDLE_CHARHANDLE::LID:
    {
        DEBUGLOG("OnSubscribeResult: COMM_BLE_GATTSVC*: %d", resultCode);
        break;
    }
    case WB_RES::LOCAL::SYSTEM_STATES_STATEID::LID:
    {
        DEBUGLOG("OnSubscribeResult: SYSTEM_STATES_STATEID: %d", resultCode);
        break;
    }
    default:
    {
        // All other notifications. These must be the client subscribed data streams
        IfchGattClient::DataSub *ds = findDataSub(resourceId);
        if (ds == nullptr)
        {
            DEBUGLOG("DataSub not found for resource: %u", resourceId);
            return;
        }

        if (!ds->subStarted)
        {
            DEBUGLOG("subStarted not set: %u", resourceId);

            // 500: Internal server error
            uint8_t errorMsg[] = {Responses::COMMAND_RESULT, ds->clientReference, Codes::INTERNAL_ERROR, Status::ERROR};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));

            ds->clean();
            return;
        }
        if (ds->subCompleted)
        {
            DEBUGLOG("subCompleted already: %u", resourceId);

            // 202: Accepted
            uint8_t errorMsg[] = {Responses::COMMAND_RESULT, ds->clientReference, Codes::ACCEPTED, Status::SUCCESS};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));

            return;
        }

        if (resultCode >= 400)
        {
            DEBUGLOG("Error subscribing to resource: %u", resourceId);

            uint8_t errorCode[2];
            errorCode[0] = resultCode & 0xFF;
            errorCode[1] = (resultCode >> 8) & 0xFF;
            uint8_t errorMsg[] = {Responses::COMMAND_RESULT, ds->clientReference, errorCode[0], errorCode[1]};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));

            ds->clean();
        }
        else
        {
            ds->subCompleted = true;

            // 201: Created
            uint8_t ackMsg[] = {Responses::COMMAND_RESULT, ds->clientReference, Codes::CREATED, Status::SUCCESS};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), ackMsg, sizeof(ackMsg));
        }
    }
    break;
    }
}

void IfchGattClient::handleSendingLogbookData(const uint8_t *pData, uint32_t length)
{

    // Forward data to client in same format (offset + bytes)
    // If length > MAX_DATA_SIZE, split in two notifications
    memset(mDataMsgBuffer, 0, sizeof(mDataMsgBuffer));
    mDataMsgBuffer[0] = Responses::DATA;
    mDataMsgBuffer[1] = mLogFetchReference;

    // Copy offset
    size_t writePos = 2;
    memcpy(&(mDataMsgBuffer[writePos]), &mLogFetchOffset, sizeof(mLogFetchOffset));
    writePos += sizeof(mLogFetchOffset);

    size_t dataSize = sizeof(mDataMsgBuffer) - writePos;
    size_t firstPartLen = (length > dataSize) ? dataSize : length;
    size_t secondPartLen = length - firstPartLen;
    DEBUGLOG("firstPartLen: %d, secondPartLen: %d", firstPartLen, secondPartLen);

    if (firstPartLen > 0)
    {
        memcpy(&(mDataMsgBuffer[writePos]), pData, firstPartLen);
        writePos += firstPartLen;
        mLogFetchOffset += firstPartLen;
    }
    else
    {
        DEBUGLOG("End of file marker");
    }

    WB_RES::Characteristic logCharValue;
    logCharValue.bytes = wb::MakeArray<uint8_t>(mDataMsgBuffer, writePos);
    asyncPut(mLogCharResource, AsyncRequestOptions::Empty, logCharValue);
    mLogFetchDataSent += 1;

    if (secondPartLen > 0)
    {
        if (secondPartLen > dataSize)
        {

            DEBUGLOG("ERROR: secondPartLen > dataSize. secondPartLen: %d, dataSize: %d", secondPartLen, dataSize);
            return;
        }

        mDataMsgBuffer[0] = DATA_PART2;

        // Calc and write second offset
        writePos = 2;
        memcpy(&(mDataMsgBuffer[writePos]), &mLogFetchOffset, sizeof(mLogFetchOffset));
        writePos += sizeof(mLogFetchOffset);
        // Copy second part data
        memcpy(&(mDataMsgBuffer[writePos]), &(pData[firstPartLen]), secondPartLen);
        writePos += secondPartLen;
        mLogFetchOffset += secondPartLen;

        logCharValue.bytes = wb::MakeArray<uint8_t>(mDataMsgBuffer, writePos);
        asyncPut(mLogCharResource, AsyncRequestOptions::Empty, logCharValue);
        mLogFetchDataSent += 1;
    }
}

void IfchGattClient::unsubscribeAllStreams()
{
    for (size_t i = 0; i < MAX_DATASUB_COUNT; i++)
    {
        asyncUnsubscribe(mDataSubs[i].resourceId);
        mDataSubs[i].clean();
    }
}

void IfchGattClient::clearLogSubs()
{
    // Clear subscription table
    for (size_t i = 0; i < MAX_LOGSUB_COUNT; i++)
    {
        mLogSubs[i].clientReference = 0;
        memset(mLogSubs[i].path, 0, sizeof(mLogSubs[i].path));
    }
}

void IfchGattClient::enterLowPowerMode()
{
    DEBUGLOG("Entering low power mode");

    // Blink the LED to indicate low power mode start
    asyncPut(WB_RES::LOCAL::UI_IND_VISUAL(), AsyncRequestOptions::Empty,
             WB_RES::VisualIndTypeValues::SHORT_VISUAL_INDICATION);

    // Stop BLE advertising
    asyncDelete(WB_RES::LOCAL::COMM_BLE_ADV(), AsyncRequestOptions::Empty);

    // Unsubscribe from BLE peers (not needed while in low power)
    asyncUnsubscribe(WB_RES::LOCAL::COMM_BLE_PEERS());

    // Unsubscribe all data streams
    unsubscribeAllStreams();

    // Unsubscribe from command characteristic (only one we actually subscribe to)
    asyncUnsubscribe(mCommandCharResource);

    // Stop any pending indication timers
    if (mIndicateTimer != wb::ID_INVALID_TIMER)
    {
        stopTimer(mIndicateTimer);
        mIndicateTimer = wb::ID_INVALID_TIMER;
    }

    if (mIndicateTimeoutTimer != wb::ID_INVALID_TIMER)
    {
        stopTimer(mIndicateTimeoutTimer);
        mIndicateTimeoutTimer = wb::ID_INVALID_TIMER;
    }

    // Clear indication queue
    mIsIndicating = false;
    mIsIndicateRetry = false;
    mIndicateQueue = std::queue<IndicateRequest>();

    // Stop shutdown timer (no longer needed in low power)
    if (mShutdownTimer != wb::ID_INVALID_TIMER)
    {
        stopTimer(mShutdownTimer);
        mShutdownTimer = wb::ID_INVALID_TIMER;
    }

    // Stop log rotation timer
    if (mLogRotationTimer != wb::ID_INVALID_TIMER)
    {
        stopTimer(mLogRotationTimer);
        mLogRotationTimer = wb::ID_INVALID_TIMER;
    }

    // Turn LED off
    asyncPut(WB_RES::LOCAL::COMPONENT_LED(), AsyncRequestOptions::Empty, false);

    // Start 24h timer for hard power-off failsafe
    mLowPowerOffTimer = startTimer(POWER_OFF_TIMEOUT_MS, false);

    // Update power state
    mPowerState = POWER_LOW;
}

void IfchGattClient::exitLowPowerMode()
{
    DEBUGLOG("Exiting low power mode");

    // Blink the LED to indicate restart
    asyncPut(WB_RES::LOCAL::UI_IND_VISUAL(), AsyncRequestOptions::Empty,
             WB_RES::VisualIndTypeValues::SHORT_VISUAL_INDICATION);

    // Cancel the 24h power-off timer
    if (mLowPowerOffTimer != wb::ID_INVALID_TIMER)
    {
        stopTimer(mLowPowerOffTimer);
        mLowPowerOffTimer = wb::ID_INVALID_TIMER;
    }

    // Re-enable BLE advertising
    asyncPost(WB_RES::LOCAL::COMM_BLE_ADV(), AsyncRequestOptions::Empty);

    // Re-subscribe to BLE peers monitoring
    asyncSubscribe(WB_RES::LOCAL::COMM_BLE_PEERS());

    // Re-subscribe to GATT characteristics (service already exists from startModule)
    asyncSubscribe(mCommandCharResource, AsyncRequestOptions(NULL, 0, true));

    // Restart shutdown timer for normal operation
    setShutdownTimer();

    // Update power state
    mPowerState = POWER_NORMAL;
}

void IfchGattClient::tryResumePausedLog()
{
    if (mDataLoggerState == WB_RES::DataLoggerStateValues::DATALOGGER_LOGGING || mDataloggerTransitionPending)
    {
        DEBUGLOG("Cannot resume log - datalogger state is not ready. Current state: %d", mDataLoggerState);
        return;
    }
    if (mLogFetchInProgress || mLogListInProgress)
    {
        DEBUGLOG("Cannot resume log - log fetch or listing is in progress");
        return;
    }
    if (mResumeRotationRequestId != wb::ID_INVALID_REQUEST)
    {
        DEBUGLOG("Cannot resume log - previous resume rotation is still pending");
        return;
    }

    // Update the datalogger configuration (in case the log subs have changed)
    WB_RES::DataLoggerConfig ldConfig;
    WB_RES::DataEntry entries[MAX_LOGSUB_COUNT];
    size_t count = 0;
    for (size_t i = 0; i < MAX_LOGSUB_COUNT; i++)
    {
        DEBUGLOG("ref: %d, resource: %u, path: %s", mLogSubs[i].clientReference, mLogSubs[i].path);

        if (mLogSubs[i].clientReference != 0 &&
            strnlen(mLogSubs[i].path, sizeof(mLogSubs[i].path)) > 0)
        {
            DEBUGLOG("Add path to config: %s", mLogSubs[i].path);
            entries[count++].path = mLogSubs[i].path;
        }
    }

    // No logs subscribed
    if (count == 0)
    {
        DEBUGLOG("Cannot resume log - no log subscriptions found");
        return;
    }

    // Set new config
    ldConfig.dataEntries.dataEntry = wb::MakeArray<WB_RES::DataEntry>(entries, count);
    asyncPut(WB_RES::LOCAL::MEM_DATALOGGER_CONFIG(), AsyncRequestOptions::Empty, ldConfig);

    // Rotate the log file before resuming
    wb::Result result = asyncPost(WB_RES::LOCAL::MEM_LOGBOOK_ENTRIES(),
                                  AsyncRequestOptions(&mResumeRotationRequestId, 0, true));
    if (result >= 400)
    {
        mResumeRotationRequestId = wb::ID_INVALID_REQUEST;
        DEBUGLOG("Error requesting resume log rotation: %d", result);
    }

    DEBUGLOG("Resuming paused log");

    mDataloggerTargetState = WB_RES::DataLoggerStateValues::DATALOGGER_LOGGING;
    mDataloggerTransitionPending = true;
    mLogPaused = false;

    asyncPut(WB_RES::LOCAL::MEM_DATALOGGER_STATE(), AsyncRequestOptions::Empty, WB_RES::DataLoggerStateValues::DATALOGGER_LOGGING);
}

void IfchGattClient::finishLogList(wb::Result resultCode)
{
    if (resultCode >= 400)
    {
        DEBUGLOG("Error fetching log entries: %d", resultCode);
        if (mLogListReference != 0)
        {
            uint8_t endMsg[] = {Responses::COMMAND_RESULT, mLogListReference,
                                static_cast<uint8_t>(resultCode & 0xFF),
                                static_cast<uint8_t>((resultCode >> 8) & 0xFF)};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), endMsg, sizeof(endMsg));
        }
    }

    mLogListInProgress = false;
    mLogListReference = 0;
    mLogListLastId = 0;
    mLogListDataSent = 0;
}

void IfchGattClient::onNotify(wb::ResourceId resourceId,
                              const wb::Value &value,
                              const wb::ParameterList &rParameters)
{
    switch (resourceId.localResourceId)
    {
    case WB_RES::LOCAL::SYSTEM_STATES_STATEID::LID:
    {
        WB_RES::StateChange stateChange = value.convertTo<WB_RES::StateChange>();
        if (stateChange.stateId == WB_RES::StateIdValues::CONNECTOR)
        {
            DEBUGLOG("Lead state updated. newState: %d, powerState: %d", stateChange.newState, mPowerState);
            mLeadsConnected = stateChange.newState;

            // If studs are touched while in low power mode, wake up and resume normal operation
            if (stateChange.newState && mPowerState == POWER_LOW)
            {
                DEBUGLOG("Studs touched - exiting low power mode");
                exitLowPowerMode();
            }
        }
        return;
    }

    case WB_RES::LOCAL::COMM_BLE_PEERS::LID:
    {
        WB_RES::PeerChange peerChange = value.convertTo<WB_RES::PeerChange>();
        if (peerChange.state == peerChange.state.DISCONNECTED)
        {
            // If logging is paused, automatically try resume it when BLE disconnects.
            // If we are transitioning, fetching, or listing, resuming will be postponed
            if (mLogPaused)
            {
                DEBUGLOG("BLE disconnected while paused - resuming log");
                tryResumePausedLog();
            }

            // Skip if already in low power mode
            if (mPowerState == POWER_LOW)
            {
                DEBUGLOG("BLE disconnected while in low power mode - no action needed");
                return;
            }

            // if connection is dropped, unsubscribe all data streams so that sensor does not stay on for no reason
            unsubscribeAllStreams();

            // This creates uncertainty on the log sub state
            // If not logging, forget the log subs
            // if (mDataLoggerState != WB_RES::DataLoggerStateValues::DATALOGGER_LOGGING && !(mDataloggerTransitionPending && mDataloggerTargetState == WB_RES::DataLoggerStateValues::DATALOGGER_LOGGING))
            // {
            //     clearLogSubs();
            // }

            if (mIndicateTimer != wb::ID_INVALID_TIMER)
            {
                stopTimer(mIndicateTimer);
                mIndicateTimer = wb::ID_INVALID_TIMER;
            }
            if (mIndicateTimeoutTimer != wb::ID_INVALID_TIMER)
            {
                stopTimer(mIndicateTimeoutTimer);
                mIndicateTimeoutTimer = wb::ID_INVALID_TIMER;
            }

            mIsIndicating = false;
            mIsIndicateRetry = false;
            mIndicateQueue = std::queue<IndicateRequest>();

            // Clear pending operations
            mLogListReference = 0;
            mLogFetchReference = 0;
            mGetTimeReference = 0;
            mSetUTCTimeReference = 0;
            mGetInfoReference = 0;
            mGetBatteryReference = 0;
            mGetLoggingReference = 0;
            mDataloggerStateReference = 0;

            setShutdownTimer();
        }
        else if (peerChange.state == peerChange.state.CONNECTED)
        {
            stopTimer(mShutdownTimer);
            mShutdownTimer = wb::ID_INVALID_TIMER;
        }
        return;
    }

    case WB_RES::LOCAL::COMM_BLE_GATTSVC_SVCHANDLE_CHARHANDLE::LID:
    {
        WB_RES::LOCAL::COMM_BLE_GATTSVC_SVCHANDLE_CHARHANDLE::SUBSCRIBE::ParameterListRef parameterRef(rParameters);

        if (parameterRef.getCharHandle() == mCommandCharHandle)
        {
            const WB_RES::Characteristic &charValue = value.convertTo<const WB_RES::Characteristic &>();

            DEBUGLOG("onNotify: mCommandCharHandle: len: %d", charValue.bytes.size());

            handleIncomingCommand(charValue.bytes);
        }
        return;
    }

    case WB_RES::LOCAL::MEM_LOGBOOK_BYID_LOGID_DATA::LID:
    {
        // TODO this would leave the logbook in an invalid state
        // if (mLogFetchReference == 0)
        // {
        // The client lost connection while fetching a log.
        // Unsubscribe from the logbook

        // Current library requires to read the log till the end
        // This stops prematurely if the client disconnects while
        // fetching a log. If a request is then made to list the logs, the
        // device will crash
        // Uncomment when fixed in the core lib

        // asyncUnsubscribe(WB_RES::LOCAL::MEM_LOGBOOK_BYID_LOGID_DATA(), AsyncRequestOptions::Empty, mLogIdToFetch);
        // mLogIdToFetch = 0;
        // return;
        // }

        // Handle special case of subscribing logbook data
        const auto &dataNotification = value.convertTo<const WB_RES::LogDataNotification &>();
        const size_t length = dataNotification.bytes.size();
        DEBUGLOG("Logbook data notification. offset: %d, length: %d", dataNotification.offset, length);

        // Only send data if the client is still connected
        if (mLogFetchReference != 0)
        {
            // Forward data to client in same format (offset + bytes)
            // If length > MAX_DATA_SIZE, split in two notifications
            memset(mDataMsgBuffer, 0, sizeof(mDataMsgBuffer));
            mDataMsgBuffer[0] = Responses::DATA;
            mDataMsgBuffer[1] = mLogFetchReference;

            // Copy offset
            size_t writePos = 2;
            memcpy(&(mDataMsgBuffer[writePos]), &(dataNotification.offset), sizeof(dataNotification.offset));
            writePos += sizeof(dataNotification.offset);
            size_t dataSize = sizeof(mDataMsgBuffer) - writePos;
            size_t firstPartLen = (length > dataSize) ? dataSize : length;
            size_t secondPartLen = length - firstPartLen;
            DEBUGLOG("firstPartLen: %d, secondPartLen: %d", firstPartLen, secondPartLen);
            if (firstPartLen > 0)
            {
                memcpy(&(mDataMsgBuffer[writePos]), &(dataNotification.bytes[0]), firstPartLen);
                writePos += firstPartLen;
            }
            else
            {
                DEBUGLOG("End of file marker");
            }

            WB_RES::Characteristic logCharValue;
            logCharValue.bytes = wb::MakeArray<uint8_t>(mDataMsgBuffer, writePos);
            asyncPut(mLogCharResource, AsyncRequestOptions::Empty, logCharValue);

            // If the data is larger than the buffer, send the second part
            // only if the client is still connected
            if (secondPartLen > 0 && mLogFetchReference != 0)
            {
                if (secondPartLen > dataSize)
                {

                    DEBUGLOG("ERROR: secondPartLen > dataSize. secondPartLen: %d, dataSize: %d", secondPartLen, dataSize);
                    return;
                }

                mDataMsgBuffer[0] = DATA_PART2;

                // Calc and write second offset
                writePos = 2;
                uint32_t secondOffset = dataNotification.offset + firstPartLen;
                memcpy(&(mDataMsgBuffer[writePos]), &secondOffset, sizeof(secondOffset));
                writePos += sizeof(secondOffset);
                // Copy second part data
                memcpy(&(mDataMsgBuffer[writePos]), &(dataNotification.bytes[firstPartLen]), secondPartLen);
                writePos += secondPartLen;

                logCharValue.bytes = wb::MakeArray<uint8_t>(mDataMsgBuffer, writePos);
                asyncPut(mLogCharResource, AsyncRequestOptions::Empty, logCharValue);
            }
        }

        // Clean up the log fetch state if the fetch is over
        if (length == 0)
        {
            mLogFetchReference = 0;
            mLogFetchInProgress = false;
            return;
        }

        return;
    }

    default:
    {
        // All other notifications. These must be the client subscribed data streams
        IfchGattClient::DataSub *ds = findDataSub(resourceId);
        if (ds == nullptr)
        {
            DEBUGLOG("DataSub not found for resource: %u", resourceId);
            return;
        }

        DEBUGLOG("DS clientReference: %u", ds->clientReference);
        DEBUGLOG("DS subStarted: %u", ds->subStarted);
        DEBUGLOG("DS subCompleted: %u", ds->subCompleted);

        // Make sure we can serialize the data
        size_t length = getSbemLength(resourceId.localResourceId, value);
        if (length == 0)
        {
            DEBUGLOG("No length for localResourceId: %u", resourceId.localResourceId);
            return;
        }

        // Forward data to client
        memset(mDataMsgBuffer, 0, sizeof(mDataMsgBuffer));
        mDataMsgBuffer[0] = Responses::DATA;
        mDataMsgBuffer[1] = ds->clientReference;

        size_t writePos = 2;
        size_t dataSize = sizeof(mDataMsgBuffer) - 2;
        size_t firstPartLen = (length > dataSize) ? dataSize : length;
        size_t secondPartLen = length - firstPartLen;
        DEBUGLOG("firstPartLen: %d, secondPartLen: %d", firstPartLen, secondPartLen);

        // Write the first part of notification value
        length = writeToSbemBuffer(&mDataMsgBuffer[2], dataSize, 0, resourceId.localResourceId, value);
        if (length != firstPartLen)
        {
            DEBUGLOG("writeToSbemBuffer returned unexpected length: %d, expected: %d", length, firstPartLen);
        }
        writePos += firstPartLen;

        WB_RES::Characteristic dataCharValue;
        dataCharValue.bytes = wb::MakeArray<uint8_t>(mDataMsgBuffer, writePos);
        asyncPut(mDataCharResource, AsyncRequestOptions::Empty, dataCharValue);

        if (secondPartLen > 0)
        {
            mDataMsgBuffer[0] = DATA_PART2;
            writePos = 2;
            // Write the second part of data starting from offset "firstPartLen"
            length = writeToSbemBuffer(&mDataMsgBuffer[2], dataSize, firstPartLen, resourceId.localResourceId, value);
            if (length != secondPartLen)
            {
                DEBUGLOG("writeToSbemBuffer returned unexpected length: %d, expected: %d", length, secondPartLen);
            }
            writePos += secondPartLen;
            // And send it
            dataCharValue.bytes = wb::MakeArray<uint8_t>(mDataMsgBuffer, writePos);
            asyncPut(mDataCharResource, AsyncRequestOptions::Empty, dataCharValue);
        }
        return;
    }
    }
}

void IfchGattClient::onPostResult(wb::RequestId requestId,
                                  wb::ResourceId resourceId,
                                  wb::Result resultCode,
                                  const wb::Value &rResultData)
{
    DEBUGLOG("IfchGattClient::onPostResult: %d", resultCode);

    switch (resourceId.localResourceId)
    {
    case WB_RES::LOCAL::COMM_BLE_GATTSVC::LID:
    {
        if (resultCode == wb::HTTP_CODE_CREATED)
        {
            // Custom Gatt service was created
            mSensorSvcHandle = (int32_t)rResultData.convertTo<uint16_t>();
            DEBUGLOG("Custom Gatt service was created. handle: %d", mSensorSvcHandle);

            // Request more info about created svc so we get the char handles
            asyncGet(WB_RES::LOCAL::COMM_BLE_GATTSVC_SVCHANDLE(), AsyncRequestOptions(NULL, 0, true), mSensorSvcHandle);
            // Note: The rest of the init is performed in onGetResult()
        }
        else
        {
            DEBUGLOG("Error creating custom Gatt service: %d", resultCode);
        }
        break;
    }
    case WB_RES::LOCAL::COMM_BLE_ADV::LID:
    {
        if (resultCode < 400)
        {
            DEBUGLOG("BLE advertising started successfully");
        }
        else
        {
            DEBUGLOG("Error starting BLE advertising: %d", resultCode);
        }
        break;
    }
    case WB_RES::LOCAL::MEM_LOGBOOK_ENTRIES::LID:
    {
        // This is the result of a log rotation request

        // If this is a resume log rotation request, no need to do anything
        if (mResumeRotationRequestId != wb::ID_INVALID_REQUEST && requestId == mResumeRotationRequestId)
        {
            mResumeRotationRequestId = wb::ID_INVALID_REQUEST;
            if (resultCode >= 400)
            {
                DEBUGLOG("Error starting resume log rotation: %d", resultCode);
            }
            else
            {
                DEBUGLOG("Resume log rotation started successfully");
            }
            return;
        }

        // Else, briefly subscribe to /Time/Detailed to get the rotation time, then unsubscribe
        if (resultCode < 400)
        {
            DEBUGLOG("Log rotation started successfully");
            if (findDataSub(WB_RES::LOCAL::TIME_DETAILED::LID) != nullptr)
            {
                DEBUGLOG("Skipping rotation time subscription: /Time/Detailed is already subscribed");
                return;
            }

            wb::Result result = asyncSubscribe(WB_RES::LOCAL::TIME_DETAILED(),
                                               AsyncRequestOptions(&mRotationTimeRequestId, 0, true));
            if (result >= 400)
            {
                DEBUGLOG("Failed to request rotation time subscription: %d", result);
            }
        }
        else
        {
            DEBUGLOG("Error starting log rotation: %d", resultCode);
        }
        break;
    }
    }
}

void IfchGattClient::onPutResult(wb::RequestId requestId,
                                 wb::ResourceId resourceId,
                                 wb::Result resultCode,
                                 const wb::Value &rResultData)
{
    DEBUGLOG("IfchGattClient::onPutResult: %d", resultCode);

    switch (resourceId.localResourceId)
    {
    case WB_RES::LOCAL::MEM_DATALOGGER_STATE::LID:
    {

        if (resultCode < 400)
        {

            mDataLoggerState = mDataloggerTargetState;

            if (mDataloggerStateReference != 0)
            {
                // 200: OK
                uint8_t ackMsg[] = {Responses::COMMAND_RESULT, mDataloggerStateReference, Codes::OK, Status::SUCCESS};
                asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), ackMsg, sizeof(ackMsg));
            }

            // If we are starting a log and a log rotation interval is set, start the log rotation timer
            if (mLogRotationInterval > 0 && mDataloggerTargetState == WB_RES::DataLoggerStateValues::DATALOGGER_LOGGING)
            {
                mLogRotationTimer = startTimer(mLogRotationInterval, true);
            }
            else
            {
                // Stop the timer if it was running
                if (mLogRotationTimer != wb::ID_INVALID_TIMER)
                {
                    stopTimer(mLogRotationTimer);
                    mLogRotationTimer = wb::ID_INVALID_TIMER;
                }
            }
        }
        else
        {
            DEBUGLOG("Error setting Datalogger state: %d", resultCode);

            if (mDataloggerStateReference != 0)
            {
                uint8_t errorCode[2];
                errorCode[0] = resultCode & 0xFF;
                errorCode[1] = (resultCode >> 8) & 0xFF;
                uint8_t errorMsg[] = {Responses::COMMAND_RESULT, mDataloggerStateReference, errorCode[0], errorCode[1]};
                asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));
            }
        }

        mDataloggerStateReference = 0;
        mDataloggerTargetState = WB_RES::DataLoggerStateValues::DATALOGGER_INVALID;
        mDataloggerTransitionPending = false;
        break;
    }
    case WB_RES::LOCAL::TIME::LID:
    {
        if (mSetUTCTimeReference == 0)
        {
            // No pending SET_UTCTIME request
            break;
        }

        if (resultCode < 400)
        {
            // 200: OK
            uint8_t ackMsg[] = {Responses::COMMAND_RESULT, mSetUTCTimeReference, Codes::OK, Status::SUCCESS};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), ackMsg, sizeof(ackMsg));
        }
        else
        {
            DEBUGLOG("Error setting time: %d", resultCode);

            uint8_t errorCode[2];
            errorCode[0] = resultCode & 0xFF;
            errorCode[1] = (resultCode >> 8) & 0xFF;
            uint8_t errorMsg[] = {Responses::COMMAND_RESULT, mSetUTCTimeReference, errorCode[0], errorCode[1]};
            asyncPutIndicate(mResponseCharResource, AsyncRequestOptions(NULL, 0, true), errorMsg, sizeof(errorMsg));
        }

        mSetUTCTimeReference = 0;
        break;
    }
    }

    // We just completed an INDICATE request
    if (resourceId == mResponseCharResource && mIndicateTimer == wb::ID_INVALID_TIMER)
    {
        // Stop the indicate timeout timer as we got a response from the client
        if (mIndicateTimeoutTimer != wb::ID_INVALID_TIMER)
        {
            stopTimer(mIndicateTimeoutTimer);
            mIndicateTimeoutTimer = wb::ID_INVALID_TIMER;
        }

        // Schedule next INDICATE
        mIndicateTimer = startTimer(INDICATE_DELAY, false);
    }
}

/** @see whiteboard::ResourceClient::onDeleteResult */
void IfchGattClient::onDeleteResult(wb::RequestId requestId,
                                    wb::ResourceId resourceId,
                                    wb::Result resultCode,
                                    const wb::Value &rResultData)
{
    DEBUGLOG("IfchGattClient::onDeleteResult: resourceId=%u, resultCode=%d", resourceId, resultCode);

    switch (resourceId.localResourceId)
    {
    case WB_RES::LOCAL::COMM_BLE_ADV::LID:
    {
        if (resultCode < 400)
        {
            DEBUGLOG("BLE advertising stopped successfully");
        }
        else
        {
            DEBUGLOG("Error stopping BLE advertising: %d", resultCode);
        }
        break;
    }
    }
}

// Auto shutdown behaviour
void IfchGattClient::setShutdownTimer()
{
    // Start timer
    mShutdownTimer = startTimer(LED_BLINKING_PERIOD, true);

    // Reset timeout mCounter
    mCounter = 0;
}

void IfchGattClient::onTimer(wb::TimerId timerId)
{
    if (timerId == wb::ID_INVALID_TIMER)
    {
        return;
    }

    else if (timerId == mShutdownTimer)
    {
        // Check leads connection and datalogger state. if either is on, reset counter
        // NOTE: Trust that this module and datalogger are in same thread so the call is synchronous
        STATIC_VERIFY(WB_EXEC_CTX_APPLICATION == WB_RES::LOCAL::MEM_DATALOGGER_STATE::EXECUTION_CONTEXT, DataLogger_must_be_application_thread);

        asyncGet(WB_RES::LOCAL::MEM_DATALOGGER_STATE());

        // If log was paused, try to resume it
        if (mLogPaused)
        {
            DEBUGLOG("Log paused and datalogger ready. Resuming log");
            tryResumePausedLog();
        }

        if (mDataloggerTransitionPending || mLeadsConnected || mDataLoggerState == WB_RES::DataLoggerStateValues::DATALOGGER_LOGGING || mLogFetchInProgress || mLogListInProgress)
        {
            DEBUGLOG("transition pending [%d], leads connected [%d], datalogger state [%d], log fetching [%d], log listing [%d]. postponing shutdown", mDataloggerTransitionPending, mLeadsConnected, mDataLoggerState, mLogFetchInProgress, mLogListInProgress);
            mCounter = 0;
            return;
        }

        // Ok, no reason to stay awake. keep incrementing and blinking
        mCounter += LED_BLINKING_PERIOD;

        if (mCounter < AVAILABILITY_TIME)
        {
            asyncPut(WB_RES::LOCAL::UI_IND_VISUAL(), AsyncRequestOptions::Empty,
                     WB_RES::VisualIndTypeValues::SHORT_VISUAL_INDICATION);
            return;
        }
        else
        {
            // 60s availability timeout reached. Enter low power mode instead of full power-off
            enterLowPowerMode();
        }
    }

    else if (timerId == mLowPowerOffTimer)
    {
        // 24h timeout in low power mode. Perform hard power-off with wake circuit preparation
        DEBUGLOG("24h low power timeout reached. Entering full power-off mode");

        mLowPowerOffTimer = wb::ID_INVALID_TIMER;

        // Prepare AFE to wake-up mode
        asyncPut(WB_RES::LOCAL::COMPONENT_MAX3000X_WAKEUP(),
                 AsyncRequestOptions(NULL, 0, true), (uint8_t)1);

        // Make PUT request to switch LED on for indication
        asyncPut(WB_RES::LOCAL::COMPONENT_LED(), AsyncRequestOptions::Empty, true);

        // Make PUT request to enter full power off mode
        asyncPut(WB_RES::LOCAL::SYSTEM_MODE(), AsyncRequestOptions(NULL, 0, true), // true = Force async
                 WB_RES::SystemModeValues::FULLPOWEROFF);
    }

    else if (timerId == mIndicateTimer)
    {
        // We just completed an INDICATE request
        // Send the next one
        mIndicateTimer = wb::ID_INVALID_TIMER;
        putNextIndicate();
    }

    else if (timerId == mIndicateTimeoutTimer)
    {
        // Timeout for INDICATE
        mIndicateTimeoutTimer = wb::ID_INVALID_TIMER;

        // If this is the second try, drop and move on
        if (mIsIndicateRetry)
        {
            DEBUGLOG("Indicate timeout - dropping message");
            mIsIndicateRetry = false;
            putNextIndicate();
        }

        // If this is the first try, resend the last message
        else
        {
            DEBUGLOG("Indicate timeout - retrying last message");
            mIsIndicateRetry = true;
            putIndicate();
        }
    }

    else if (timerId == mLogRotationTimer)
    {
        // Log rotation timer expired. Rotate logs
        DEBUGLOG("Rotating logs");

        asyncPost(WB_RES::LOCAL::MEM_LOGBOOK_ENTRIES(), AsyncRequestOptions(NULL, 0, true));
    }
}

// Logger behaviour
IfchGattClient::LogSub *IfchGattClient::findLogSubByRef(const uint8_t clientReference)
{
    for (size_t i = 0; i < MAX_LOGSUB_COUNT; i++)
    {
        const LogSub &ls = mLogSubs[i];
        if (ls.clientReference == clientReference)
            return &(mLogSubs[i]);
    }
    return nullptr;
}

IfchGattClient::LogSub *IfchGattClient::getFreeLogSubSlot()
{
    for (size_t i = 0; i < MAX_LOGSUB_COUNT; i++)
    {
        const LogSub &ls = mLogSubs[i];
        if (ls.clientReference == 0)
            return &(mLogSubs[i]);
    }
    return nullptr;
}
