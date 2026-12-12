// SPDX-License-Identifier: GPL-2.0-or-later
#include <Utils.h>
#include <powermeter/json/http/Provider.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <mbedtls/sha256.h>
#include <base64.h>
#include <ESPmDNS.h>
#include <LogHelper.h>
#include "Statistic.h"

#undef TAG
static const char* TAG = "powerMeter";
static const char* SUBTAG = "HTTP/JSON";

namespace PowerMeters::Json::Http {

Provider::~Provider()
{
    _taskDone = false;

    std::unique_lock<std::mutex> lock(_pollingMutex);
    _stopPolling = true;
    lock.unlock();

    _cv.notify_all();

    if (_taskHandle != nullptr) {
        while (!_taskDone) { delay(10); }
        _taskHandle = nullptr;
    }
}

bool Provider::init()
{
    for (uint8_t i = 0; i < POWERMETER_HTTP_JSON_MAX_VALUES; i++) {
        auto const& valueConfig = _cfg.Values[i];

        _httpGetters[i] = nullptr;

        if (i == 0 || (_cfg.IndividualRequests && valueConfig.Enabled)) {
            _httpGetters[i] = std::make_unique<HttpGetter>(valueConfig.HttpRequest);
        }

        if (!_httpGetters[i]) { continue; }

        if (_httpGetters[i]->init()) {
            _httpGetters[i]->addHeader("Content-Type", "application/json");
            _httpGetters[i]->addHeader("Accept", "application/json");
            continue;
        }

        DTU_LOGE("Initializing HTTP getter for value %d failed: %s",
                 i + 1, _httpGetters[i]->getErrorText());
        return false;
    }

    return true;
}

void Provider::loop()
{
    if (_taskHandle != nullptr) { return; }

    std::unique_lock<std::mutex> lock(_pollingMutex);
    _stopPolling = false;
    _pausePolling = false;
    lock.unlock();

    uint32_t constexpr stackSize = 6144;
    xTaskCreate(Provider::pollingLoopHelper, "PM:HTTP+JSON",
            stackSize, this, 1/*prio*/, &_taskHandle);
}

void Provider::pollingLoopHelper(void* context)
{
    auto pInstance = static_cast<Provider*>(context);
    pInstance->pollingLoop();
    pInstance->_taskDone = true;
    vTaskDelete(nullptr);
}

void Provider::pollingLoop()
{
    std::unique_lock<std::mutex> lock(_pollingMutex);

    // debug variables
    uint32_t lastPrint = 0;
    uint16_t dataCounter = 0;
    uint16_t identicalDataCounter = 0;
    uint16_t errorCount = 0;
    float lastTotalPower = 0.0f;
    WeightedAVG<uint32_t> avgPollTime{50};     // average poll time
    WeightedAVG<uint32_t> avgIntervalTime{50}; // average interval time
    WeightedAVG<uint32_t> avgPauseTime{50};    // average pause time

    // polling configuration
    bool usePauseInterval  = false;
    uint32_t intervalMillis = _cfg.PollingIntervalMs;
    uint32_t minWaitMillis = intervalMillis / 2;
    uint32_t sleepMs = 0;
    uint32_t pollEnd = 0;
    uint32_t pauseStart = 0;

    while (!_stopPolling) {
        uint32_t now = millis();

        // determine the sleep duration based on pause or polling interval
        if (_pausePolling) {
            sleepMs = _pauseDuration;
            usePauseInterval = true;
            _trigger = false; // reset the trigger when entering pause
            pauseStart = now; // do logging correctly
        } else {
            uint32_t elapsedStart = now - _lastPoll;
            uint32_t elapsedEnd = now - pollEnd;

            // keep the normal polling interval or at least the minimum poll wait time
            uint32_t remainingInterval = elapsedStart < intervalMillis ? intervalMillis - elapsedStart : 0;
            uint32_t remainingMinPollWait = elapsedEnd < minWaitMillis ? minWaitMillis - elapsedEnd : 0;
            sleepMs = std::max(remainingInterval, remainingMinPollWait);

            usePauseInterval = false;
        }

        const uint16_t pauseID = _pauseID;
        if (sleepMs > 0) {
            _cv.wait_for(lock, std::chrono::milliseconds(sleepMs), [this] { return (_stopPolling || _trigger); }); // releases the mutex
        }
        _trigger = false; // reset the trigger after waking up

        // skip polling if stopping, newly paused, or the pause was retriggered while waiting
        if (_stopPolling || (_pausePolling && (!usePauseInterval || (pauseID != _pauseID)))) {
            continue;
        }

        // to avoid endless pause, reset the pause flag before starting the next poll
        _pausePolling = false;

        // record the average interval or pause time
        uint32_t pollStart = millis();
        if (_lastPoll > 0) {
            if (usePauseInterval) {
                avgPauseTime.addNumber(pollStart - pauseStart);
            } else {
                avgIntervalTime.addNumber(pollStart - _lastPoll);
            }
        }
        usePauseInterval = false;

        _lastPoll = pollStart; // used for calculating the next polling interval

        lock.unlock(); // polling can take quite some time
        auto res = poll();
        lock.lock();

        pollEnd = millis();

        if (std::holds_alternative<String>(res)) {
            DTU_LOGE("%s", std::get<String>(res).c_str());
            errorCount++;
        } else {
            float currentTotalPower = getPowerTotal();
            if ((currentTotalPower == lastTotalPower) && (currentTotalPower != 0.0f)) { identicalDataCounter++; }
            lastTotalPower = currentTotalPower;

            DTU_LOGD("New total: %.2fW", currentTotalPower);
        }

        // record the average poll time
        avgPollTime.addNumber(pollEnd - pollStart);

        // prevent overflow of the counters by halving them when reaching 10.000,
        // which is sufficient for calculating the percentage of data
        if (dataCounter == 10000) {
            dataCounter /= 2;
            identicalDataCounter /= 2;
            errorCount /= 2;
        }
        dataCounter++;

        // periodic information output
        if (DTU_LOG_IS_INFO && (pollEnd - lastPrint > 30 * 1000)) {
            lastPrint = pollEnd;
            DTU_LOGI("Configured interval time: %ums, Settling time: %ums", _cfg.PollingIntervalMs, _cfg.SettlingTimeMs);
            DTU_LOGI("Average interval time: %ums, [Min: %u, Max: %u]",
                avgIntervalTime.getAverage(), avgIntervalTime.getMin(), avgIntervalTime.getMax());
            DTU_LOGI("Average poll time: %ums, [Min: %u, Max: %u]",
                avgPollTime.getAverage(), avgPollTime.getMin(), avgPollTime.getMax());
            DTU_LOGI("Average pause time: %ums, [Min: %u, Max: %u]",
                avgPauseTime.getAverage(), avgPauseTime.getMin(), avgPauseTime.getMax());

            if (dataCounter >= 10) {
                DTU_LOGI("Http/Poll errors: %.1f%% [%u of %u polls]",
                    (static_cast<float>(errorCount) / static_cast<float>(dataCounter)) * 100.0f,
                    errorCount, dataCounter);
                DTU_LOGI("Identical data: %.1f%% [%u of %u polls]",
                    (static_cast<float>(identicalDataCounter) / static_cast<float>(dataCounter)) * 100.0f,
                    identicalDataCounter, dataCounter);
            }
        }
    }
}

Provider::poll_result_t Provider::poll()
{
    JsonDocument jsonResponse;
    auto pollStart = millis(); // used as timestamp for the data points

    auto prefixedError = [](uint8_t idx, char const* err) -> String {
        String res("Value ");
        res.reserve(strlen(err) + 16);
        return res + String(idx + 1) + ": " + err;
    };

    for (uint8_t i = 0; i < POWERMETER_HTTP_JSON_MAX_VALUES; i++) {
        auto const& cfg = _cfg.Values[i];

        if (!cfg.Enabled) {
            continue;
        }

        auto const& upGetter = _httpGetters[i];

        if (upGetter) {
            auto res = upGetter->performGetRequest();
            if (!res) {
                return prefixedError(i, upGetter->getErrorText());
            }

            auto pStream = res.getStream();
            if (!pStream) {
                return prefixedError(i, "Programmer error: HTTP request yields no stream");
            }

            const DeserializationError error = deserializeJson(jsonResponse, *pStream);
            if (error) {
                String msg("Unable to parse server response as JSON: ");
                msg += error.c_str();
                // the stream returns no more data if the server stalls for
                // longer than the timeout (rounded to seconds).
                if (error == DeserializationError::IncompleteInput ||
                        error == DeserializationError::EmptyInput) {
                    msg += ". If the server is slow, try a higher timeout (currently ";
                    msg += cfg.HttpRequest.Timeout;
                    msg += " ms).";
                }
                return prefixedError(i, msg.c_str());
            }
        }

        auto pathResolutionResult = Utils::getJsonValueByPath<float>(jsonResponse, cfg.JsonPath);
        if (!pathResolutionResult.second.isEmpty()) {
            return prefixedError(i, pathResolutionResult.second.c_str());
        }

        // this value is supposed to be in Watts and positive if energy is consumed
        float newValue = pathResolutionResult.first;

        switch (cfg.PowerUnit) {
            case Unit_t::MilliWatts:
                newValue /= 1000;
                break;
            case Unit_t::KiloWatts:
                newValue *= 1000;
                break;
            default:
                break;
        }

        if (cfg.SignInverted) { newValue *= -1; }

        // Note: we use the poll start time as timestamp for the data point, because this is more safe
        // and represents better the time when the measurement was taken
        {
            auto scopedLock = _dataCurrent.lock();
            switch (i) {
                case 0:
                    _dataCurrent.add<DataPointLabel::PowerL1>(newValue, false, pollStart);
                    break;

                case 1:
                    _dataCurrent.add<DataPointLabel::PowerL2>(newValue, false, pollStart);
                    break;

                case 2:
                    _dataCurrent.add<DataPointLabel::PowerL3>(newValue, false, pollStart);
                    break;

                default:
                    break;
            }
        }
    }

    return _dataCurrent;
}

bool Provider::isDataValid() const
{
    uint32_t lastUpdate = getLastUpdate(); // get the timestamp only once to avoid race conditions
    uint32_t age = millis() - lastUpdate;

    // consider data valid if last update was within 3 polling intervals, but at least 6 seconds
    return lastUpdate > 0 && (age < std::max(6000u, 3 * _cfg.PollingIntervalMs));
}

void Provider::setPause(uint32_t duration)
{
    {
        std::lock_guard<std::mutex> lock(_pollingMutex);

        // if the polling task is not running, we don't need to notify it
        if (_stopPolling || (_taskHandle == nullptr)) {
            DTU_LOGE("polling task is not running or current pause not finished");
            return;
        }

        if (duration == 0) {
            if (!_pausePolling) { return; } // if we are not currently paused, no need to resume
            _pausePolling = false;
            DTU_LOGD("resuming from pause");
        } else {
            _pausePolling = true;
            _pauseID++; // to allow re-triggering the pause
            duration = std::clamp(duration, 100u, 15u * 1000u); // range 100ms to 15s
            _pauseDuration = duration;
            DTU_LOGD("pause for a duration of: %ums [min: 100ms, max: 15s]", _pauseDuration);
        }
        _trigger = true;
    }

    // notify the polling task
    _cv.notify_all();
}

} // namespace PowerMeters::Json::Http
