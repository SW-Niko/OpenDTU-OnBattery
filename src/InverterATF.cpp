// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 SW-Nico

/* Inverter-ATF (Inverter - Adaptive Transfer Function)
 *
 * The linear transfer function "Limit = m * Power" of the inverter is not always linear. Especially at low power values
 * (below 15%) and high power values (above 80%) in combination with 24VDC, the HM-xxx inverter often shows a non linear behavior.
 * The negative effects are: Oscillations of the power, reduced efficiency and forcing the inverter into standby mode.
 * The problem can be solved with an adaptive transfer function (ATF).
 *
 * 30.01.2025 - 0.1 - First version
 * 06.03.2025 - 0.2 - Double search to find the left and right value and keep the array increasing
 * 30.10.2025 - 0.3 - Use 'Runtime Data' to store the correction table, add shared mutex for thread safety
 * 27.11.2025 - 0.4 - Improved range checks and averaging of new values
 * 07.01.2026 - 0.5 - Improved validation checks and speed optimizations
 * 01.06.2026 - 0.6 - Improved handling of the 'Runtime Data'
 * 01.10.2026 - 0.7 - Use cache for ATF data arrays to allow safe transfer between instances, allow 4 inverters
 * 25.10.2026 - 0.8 - Added detection of the flicker zone
 * 14.12.2026 - 1.0 - Polish and finalize the ATF implementation
 */

#include <LogHelper.h>
#include <algorithm>
#include <array>
#include <new>
#include "Configuration.h"
#include "InverterATF.h"

#undef TAG
static const char* TAG = "ATF";
#define SUBTAG _serialPrefix

// runtime data key
static constexpr const char* DATA = "data";
static constexpr const char* FZ_DATA = "flicker zone";

static constexpr float MAX_ACCEPTABLE_FACTOR = 1.15f;   // 15% maximum factor for the power value compared to the nominal inverter power
static constexpr float MIN_ACCEPTABLE_POWER = 1.0f;     // 1W minimum acceptable power value
static constexpr float MAX_LINEAR_DIFF_P = 0.20f;       // +20% of the linear calculated power
static constexpr float MAX_LINEAR_DIFF_N = 0.12f;       // -12% of the linear calculated power
static constexpr float MAX_LINEAR_DIFF_A = 0.06f;       // 6% of the nominal power as absolute difference
static constexpr float MAX_OK_DIFF = 0.015f;            // 1.5% difference of 2 power values are acceptable for validation
static constexpr float AVG_LIMIT= 0.06f;                // 6% average limit for the power values
static constexpr float MAX_ACCEPTABLE_LIMIT = 68.0f;    // above 68% we accept the maximum acceptable power
static constexpr float MIN_FZD_P = 0.02f;               // 2% from the nominal power, FZ calculation
static constexpr float REDUCTION_FZ = 0.05f;            // 5% reduction, FZ calculation

// cache for ATF data arrays to allow safe transfer between instances
struct ATFCache {
    std::unique_ptr<float[]> realPower = nullptr;
    uint64_t serial = 0;
    uint16_t nomPower = 0;
    uint8_t lowerIdxFZ = 0;
    uint8_t upperIdxFZ = 0;
    float minFZ[InverterATFConstants::FZ_SIZE] = { 0.0f };
    float maxFZ[InverterATFConstants::FZ_SIZE] = { 0.0f };
};
static ATFCache mgCache[InverterATFConstants::CACHE_SIZE];


/*
 * destructor, frees the ATF data memory and unregisters the runtime provider
 */
InverterATF::~InverterATF() {

    // if not already done, unregister the runtime provider
    auto doLog = false;
    if (_registered.exchange(false)) {
        Runtime.unregisterProvider(getIdRT());
        doLog = true;
    }

    std::unique_lock<std::shared_mutex> ulock(_mutex);

    // if not already done, free the memory of the ATF data array
    if (_realPower != nullptr) {
        _realPower.reset();
        doLog = true;
    }

    if (doLog) {
        DTU_LOGD("deactivation of Inverter-ATF done");
    }
}


/*
 * activate ATF data array with linear values or request it from the runtime file
 * or move it back from the cache
 */
bool InverterATF::initATF(uint16_t const nomPower, uint64_t const serial) {

    std::unique_lock<std::shared_mutex> ulock(_mutex);

    if (_realPower != nullptr) { return true; } // already initialized

    // check if the inverter is listed in the configuration and get its name
    auto isNameAvailable = false;
    auto const& config = Configuration.get();
    for (size_t i = 0; i < INV_MAX_COUNT; ++i) {
        auto const& inv = config.Inverter[i];
        if (inv.Serial == 0ULL) { break; }
        if (inv.Serial != serial) { continue; }
        if (inv.Name[0] == '\0') { break; }

        // if available, use the name for logging purposes
        strncpy(_serialPrefix, inv.Name, sizeof(_serialPrefix) - 1);
        _serialPrefix[sizeof(_serialPrefix) - 1] = '\0';
        isNameAvailable = true;
        break;
    }

    // if no name was available in the configuration, use the serial
    if (!isNameAvailable) {
        strncpy(_serialPrefix, makeSerialString(serial).c_str(), sizeof(_serialPrefix) - 1);
        _serialPrefix[sizeof(_serialPrefix) - 1] = '\0';
    }

    // check if there is ATF data in the cache
    bool useDataFromCache = false;
    for (auto i = 0; i < InverterATFConstants::CACHE_SIZE; ++i) {
        if ((mgCache[i].realPower != nullptr) && (mgCache[i].serial == serial)) {
            useDataFromCache = true;
            break;
        }
    }

    _serial = serial;
    uint16_t useThisNomPower = 0;
    if (useDataFromCache) {
        useThisNomPower = moveDataBackFromCache();
        _activeFZ = hasActiveFZ();
        _state = InitState::CACHE_INIT;
    } else {
        useThisNomPower = nomPower;
        if (useThisNomPower != 0) {

            // allocate memory for the ATF data array
            _realPower.reset(new (std::nothrow) float[_size]());
            if (_realPower == nullptr) {
                DTU_LOGE("unable to allocate memory for Inverter-ATF");
                return false;
            }
            _state = InitState::RUNTIME_PENDING;
        }
    }

    if (useThisNomPower == 0) { return false; }

    _nomInvPower = useThisNomPower;
    _maxAcceptablePower = std::truncf(_nomInvPower * MAX_ACCEPTABLE_FACTOR);
    _absDiffPower = _nomInvPower * MAX_LINEAR_DIFF_A;
    _okDiffPower = _nomInvPower * MAX_OK_DIFF;
    _avgLimit = _nomInvPower * AVG_LIMIT;
    _minDiffFZ = _nomInvPower * MIN_FZD_P;

    // Prepare the provider before registering it with the runtime task.
    snprintf(_serialRT, sizeof(_serialRT), "atf_%s", makeSerialString(serial).c_str());
    if (!useDataFromCache) {
        resetATF();
        resetFZ();
    }
    _ready.store(true); // indicates that ATF is active and memory is allocated

    // Runtime callbacks acquire _mutex, so registration must happen outside this lock.
    ulock.unlock();
    Runtime.registerProvider(this, false);
    _registered.store(true);
    if (!useDataFromCache) { Runtime.requestReadOnNextLoop(getIdRT()); }

    DTU_LOGD("activation of Inverter-ATF done");
    return true;
}


/*
 * move ATF data into the temporary cache
 */
bool InverterATF::moveATFDataToCache(void) {

    std::unique_lock<std::shared_mutex> ulock(_mutex);

    // check if ATF data is available before moving it to the cache
    if (_realPower == nullptr) {
        DTU_LOGW("ATF data not available, skipping move to cache");
        return false;
    }

    // check if cache is available and find the first empty slot
    for (size_t i = 0; i < InverterATFConstants::CACHE_SIZE; ++i) {
        if (mgCache[i].realPower == nullptr) {

            // move the ATF data to the cache
            mgCache[i].realPower = std::move(_realPower);
            mgCache[i].serial = _serial;
            mgCache[i].nomPower = _nomInvPower;
            mgCache[i].lowerIdxFZ = _lowerIdxFZ;
            mgCache[i].upperIdxFZ = _upperIdxFZ;
            std::copy_n(_minFZ, _sizeFZ, mgCache[i].minFZ);
            std::copy_n(_maxFZ, _sizeFZ, mgCache[i].maxFZ);

            // indicate that the ATF is no longer active in this instance
            _realPower = nullptr;
            _state = InitState::OFF;
            _ready.store(false);
            DTU_LOGV("ATF data moved to temporary cache");
            return true;
        }
    }

    DTU_LOGW("ATF cache full, skipping move to cache");
    return false;
}


/*
 * move ATF data from the cache back to this instance
 */
uint16_t InverterATF::moveDataBackFromCache(void) {

    if (_realPower != nullptr) {
        DTU_LOGW("ATF data already available, skipping move");
        return 0;
    }

    for (size_t i = 0; i < InverterATFConstants::CACHE_SIZE; ++i) {

        if ((mgCache[i].realPower != nullptr) && (mgCache[i].serial == _serial)) {
            _realPower = std::move(mgCache[i].realPower);
            auto power = mgCache[i].nomPower; // store the nominal power from the cache before clearing it
            _lowerIdxFZ = mgCache[i].lowerIdxFZ;
            _upperIdxFZ = mgCache[i].upperIdxFZ;
            std::copy_n(mgCache[i].minFZ, _sizeFZ, _minFZ);
            std::copy_n(mgCache[i].maxFZ, _sizeFZ, _maxFZ);
            mgCache[i].realPower = nullptr;
            mgCache[i].serial = 0;
            mgCache[i].nomPower = 0; // clear nominal power from cache
            DTU_LOGV("ATF data moved back to instance");
            return power; // return the nominal power restored from cache
        }
    }

    DTU_LOGW("no ATF data available in temporary cache");
    return 0;
}


/*
 * return the serial numbers of the occupied cache entries
 */
std::array<uint64_t, InverterATFConstants::CACHE_SIZE> InverterATF::getATFCacheSerials() {
    std::array<uint64_t, InverterATFConstants::CACHE_SIZE> serials{};
    for (size_t i = 0; i < InverterATFConstants::CACHE_SIZE; ++i) {
        if (mgCache[i].realPower != nullptr) { serials[i] = mgCache[i].serial; }
    }
    return serials;
}


/*
 * free one cache entry, or all entries if serial is zero
 */
void InverterATF::freeATFCache(uint64_t const serial) {
    // iterate through the cache and free the allocated data
    for (size_t i = 0; i < InverterATFConstants::CACHE_SIZE; ++i) {
        if (mgCache[i].realPower == nullptr) { continue; }
        if ((serial != 0) && (mgCache[i].serial != serial)) { continue; }

        ESP_LOGV(TAG, "[%s] unused ATF data removed from temporary cache", makeSerialString(mgCache[i].serial).c_str());
        mgCache[i].realPower.reset();
        mgCache[i].realPower = nullptr;
        mgCache[i].serial = 0;
        mgCache[i].nomPower = 0;
    }
}


/*
 * update the ATF data array with a new data pair, power [W] and limit [%].
 * checks whether the values ​​are valid, calculates an average value, and ensures the consistency of the data.
 */
void InverterATF::setATFData(float const power, float const limit, uint32_t const time) {

    if (!_ready.load()) { return; }

    std::unique_lock<std::shared_mutex> ulock(_mutex);
    if (_realPower == nullptr) { return; }

    // identical timestamp check and minimum power check, skip processing and avoid annoying logs
    if ((time == _lastMeterTime) || (power < MIN_ACCEPTABLE_POWER)) { return; }
    _lastMeterTime = time;

    DTU_LOGD("Limit: %0.1f%%, Power: %0.1fW, Timestamp: %u", limit, power, time);

    // safety range check, new values must be in an predefined range compared to the linear value
    if (!rangeCheck(limit, power, true)) { return; }

    // average check: we check if new values are nearly identical with one of the 2 cached values
    // this avoids acceptance of faulty values during rapid or transient changes
    // Hint: We use 2 cached values to be more flexible on ping-pong changes
    auto useAverage = true;
    auto avgPower = power;
    for (auto i = 0; i < 2; ++i) {
        if (limit != _cachedLimit[i]) { continue; }
        if (fabs(power - _cachedPower[i]) > _okDiffPower) { continue; }

        // we have a match, we use the average of the new value and the cached value
        useAverage = false;
        avgPower = (_cachedPower[i] + avgPower) / 2.0f;
        break;
    }

    // update the cache
    _cachedLimit[1] = _cachedLimit[0];
    _cachedLimit[0] = limit;
    _cachedPower[1] = _cachedPower[0];
    _cachedPower[0] = power;
    _cache = { 0, 0.0f } ; // reset the getATFPower() cache to force recalculation

    auto idxL = static_cast<uint8_t>(limit); // remove decimal part
    auto idxR = idxL;
    if  ((limit - idxL) != 0.0f) { idxR = idxL + 1; } // we are between two indexes

    // Note: additional range checks are not necessary, because limit is between 0.1% and 100%
    // so idxL is between 0 and 100, and idxR is between 1 and 100
    auto powerL = _realPower[idxL];
    auto powerR = _realPower[idxR];
    auto newL = avgPower;
    auto newR = 0.0f;
    DTU_LOGV("old values left: %u%%, %0.1fW, old values right: %u%%, %0.1fW", idxL, powerL, idxR, powerR);

    // Check if the limit is inside the observation flicker zone.
    auto useFZ = false;
    if (checkFZ(power, limit)) {

        // protection zone learning; use the flicker zone values to update the ATF data.
        if (idxL != idxR ) {
            if (limit > indexToLimit(_upperIdxFZ)) {
                newR = _maxFZ[_upperIdxFZ];
            } else {
                newR = (_minFZ[_lowerIdxFZ] + _maxFZ[_upperIdxFZ] ) / 2.0f;
            }
            _realPower[idxR] = clampPowerToIndex(makeAveragePower(newR, _realPower[idxR], true), idxR);
        }

        if (limit < indexToLimit(_lowerIdxFZ)) {
            newL = _minFZ[_lowerIdxFZ];
        } else {
            newL = (_minFZ[_lowerIdxFZ] + _maxFZ[_upperIdxFZ] ) / 2.0f;
        }
        _realPower[idxL] = clampPowerToIndex(makeAveragePower(newL, _realPower[idxL], true), idxL);
        useFZ = true;

    } else {

        // normal learning; outside the flicker protection zone
        if (idxL != idxR ) {
            // we are between two indexes, so we calculate the new power values for the left and right index
            float oldPower = powerL + (powerR - powerL) * (limit - idxL);
            if (oldPower <= 0.0f) { oldPower = 1.0f; } // avoid division by zero
            auto diffFactor = avgPower / oldPower - 1.0f;

            // we calculate the index values (left and right)
            if (powerL > 1.0f) {
                newL = powerL * ( 1.0f + diffFactor * (1.0f - (limit - idxL)));
            } else {
                if (idxL != 0) { newL = avgPower / 2; } // if the left power is too small, we just set it to half of the new power
            }
            newR = powerR * ( 1.0f + diffFactor * (1.0f - (idxR - limit)));

            _realPower[idxR] = clampPowerToIndex(makeAveragePower(newR, _realPower[idxR], useAverage), idxR);
        }
        _realPower[idxL] = clampPowerToIndex(makeAveragePower(newL, _realPower[idxL], useAverage), idxL);

    }

    DTU_LOGV("new values left: %u%%, %0.1fW, new values right: %u%%, %0.1fW, average necessary: %s, FZ: %s",
        idxL, _realPower[idxL], idxR, _realPower[idxR], (useAverage) ? "yes" : "no", (useFZ) ? "yes" : "no");

    // we keep the array in an equal or increasing order to avoid problems if we calculate
    // the limit from the power. We check the left and the right side of the array
    // beginning from the closer changed index
    auto idxStart = ((limit - idxL) <= 0.5f) ? idxL : idxR;

    DTU_LOGV("array increasing check starting from index: %u%%", idxStart);

    // check if the right side from the start index is equal or increasing
    for (auto idx = idxStart; idx + 1 < _size; ++idx) {
        if (_realPower[idx + 1] < _realPower[idx]) {
            _realPower[idx + 1] = clampPowerToIndex(_realPower[idx], idx + 1);
        } else {
            if (idx > idxStart + 1) { break; } // we can stop if we are at least 2 indexes away from the start
        }
    }

    // check if the left side from the start index is equal or decreasing
    for (auto idx = idxStart; idx > 0; --idx) {
        if (_realPower[idx - 1] > _realPower[idx]) {
            _realPower[idx - 1] = clampPowerToIndex(_realPower[idx], idx - 1);
        } else {
            if (idx < idxStart - 1) { break; } // we can stop if we are at least 2 indexes away from the start
        }
    }
}


/*
 * return the minimum and maximum acceptable power for the given limit.
 */
std::pair<float, float> InverterATF::getPowerBounds(float const limit) const {
    auto linearPower = (_nomInvPower / 100.0f) * limit;
    auto minPower = std::min(linearPower - _absDiffPower, linearPower * (1.0f - MAX_LINEAR_DIFF_N));
    minPower = std::clamp(minPower, 0.0f, _maxAcceptablePower);
    auto maxPower = std::max(linearPower + _absDiffPower, linearPower * (1.0f + MAX_LINEAR_DIFF_P));
    maxPower = std::clamp(maxPower, 0.0f, _maxAcceptablePower);
    return { minPower, maxPower };
}


/*
 * clamp the given power to the acceptable range for the given index.
 */
float InverterATF::clampPowerToIndex(float const power, uint8_t const index) const {
    auto const [minPower, maxPower] = getPowerBounds(index);
    return std::clamp(power, minPower, maxPower);
}


/*
 * check if the given power is within the acceptable range for the given limit.
 * returns true if the power is within the acceptable range, false otherwise.
 */
bool InverterATF::rangeCheck(float const limit, float const power, bool const logFault) {
    auto const [minPower, maxPower] = getPowerBounds(limit);

    if ( (limit < 0.0f) || (limit > 100.0f) || (power < minPower) || (power > maxPower)) {

        if (logFault) {
            // store the fault values
            _faultCounter++;
            _faultPower = static_cast<uint16_t>(power);
            _faultPowerMin = static_cast<uint16_t>(minPower);
            _faultPowerMax = static_cast<uint16_t>(maxPower);
            _faultLimit = limit;
            DTU_LOGW("range check failed: %0.1f%%, %0.1fW, (Min: %0.1fW, Max: %0.1fW), skip processing",
                limit, power, minPower, maxPower);
        }
        return false;
    }
    return true;
}


/*
 * reset the ATF data to a linear distribution based on the nominal inverter power
 */
void InverterATF::resetATF() {
    auto powerStep = static_cast<float>( _nomInvPower ) / (_size - 1);
    for (auto idx = 0; idx < _size; ++idx) {
        _realPower[idx] = powerStep * idx;
    }
}

/*
 * we calculate a weighted average of 20% if:
 *  - averaging is requested, or
 *  - the difference between the new and old value is below the average limit.
 * in all other cases, we just use the new value.
 * FZ-derived data may update a protected index; normal learning may not.
 */
float InverterATF::makeAveragePower(float newValue, float const oldValue, bool const average) {

    auto overrideAverage = (std::abs(newValue - oldValue) < _avgLimit) ? true : average;
    auto back = (overrideAverage) ? (newValue + oldValue * 4.0f) / 5.0f : newValue;
    if (back > _maxAcceptablePower) { back = _maxAcceptablePower; }

    return back;
}


/*
 * get the power [W] of the given limit [%]
 * if the limit is between two values, then we do a linear interpolation
 * Note: We cache the last limit and power value to speed up repeated calls with the same limit
 * no need to consider the flicker zone here, because the DPL handles power
 */
uint16_t InverterATF::getATFPower(float const limit) const {

    if (!_ready.load()) { return 0; }

    {
        std::shared_lock<std::shared_mutex> slock(_mutex);

        if (_realPower == nullptr) { return 0; }
        if (limit <= 0.0f) { return 0; }
        if (limit >= 100.0f) { return static_cast<uint16_t>(_realPower[_size - 1] + 0.5f); }

        // shortcut, check the cache, if the new limit is the same as the last limit
        if (limit == _cache.second) { return _cache.first; }

    } // end of shared lock

    // cache miss -> unique lock to compute and update cache
    std::unique_lock<std::shared_mutex> ulock(_mutex);
    if (_realPower == nullptr) { return 0; }

    // re-check under exclusive lock
    if (limit == _cache.second) { return _cache.first; }

    // limit is between 0 and 100, so we can safely convert to uint8_t
    // idx is between 0 and 99, so idx+1 is between 1 and 100, safe to access the array without further range checks
    auto idx = static_cast<uint8_t>(limit); // remove decimal part
    float power = 0.0f;
    if (limit == static_cast<float>(idx)) {
        power = _realPower[idx]; // exact match
    } else {
        float m = (_realPower[idx + 1] - _realPower[idx]);   // 1% step
        power = _realPower[idx] + m * (limit - static_cast<float>(idx));
    }
    _cache.first = static_cast<uint16_t>(power + 0.5f); // round to nearest integer
    _cache.second = limit;                              // store the new limit in the cache

    DTU_LOGD("given limit: %0.1f%%, calculated power: %uW", _cache.second, _cache.first);

    return _cache.first;
}


/*
 * get the limit [%] of the given power [W]
 * if the limit is between two index values, then we do a linear interpolation
 * Note: We do not cache the result here, because the function is called on the end of the power limiter loop
 * and the next step will be an ATF data update anyway.
 */
float InverterATF::getATFLimit(uint16_t const power) {

    if (!_ready.load()) { return 0.0f; }

    std::unique_lock<std::shared_mutex> ulock(_mutex);
    if (_realPower == nullptr) { return 0.0f; }

    // range checks
    if (power <= 0) { return 0.0f; }
    auto fPower = static_cast<float>(power);
    if (fPower >= _realPower[_size - 1]) { return 100.0f; }

    // check if the power is within the active flicker zone
    // todo: consider to check if the inverters lower power limit is also within the flicker zone
    if (_activeFZ && (fPower >= _minFZ[_lowerIdxFZ]) && (fPower <= _maxFZ[_upperIdxFZ])) {

        auto mid = (_minFZ[_lowerIdxFZ] + _maxFZ[_upperIdxFZ]) / 2.0f;
        auto fzIndex = (fPower <= mid) ? _lowerIdxFZ : _upperIdxFZ;
        auto fzLimit = indexToLimit(fzIndex);

        // to be sure the flicker zone is still correct, we must allow to use the
        // flicker zone boundaries from time to time
        if ((millis() - _lastAllowedFZMillis) > (2 * 60 * 1000)) {
            _lastAllowedFZMillis = millis();
        } else {
            fzLimit = (fPower <= mid) ? fzLimit - 0.1f : fzLimit + 0.1f;
        }
        fzLimit = std::clamp(fzLimit, 0.0f, 100.0f);

        DTU_LOGD("given power: %uW, flicker zone limit: %0.1f%%", power, fzLimit);
        return fzLimit;
    }

    // search from min W to max W (index 1 to 100) to find the left index
    auto equalFound = false;
    uint8_t idxLeft = 0;
    for (uint8_t idx = 1; idx < _size; ++idx) {
        if (fPower < _realPower[idx]) {
            idxLeft = idx - 1;
            break;
        } else if (fPower == _realPower[idx]) {
            idxLeft = idx;
            equalFound = true;
            break;
        }
    }
    if (idxLeft >= _size) { idxLeft = _size - 1; } // safety check
    auto limit = static_cast<float>(idxLeft);

    // linear interpolation is not necessary if
    // the left power value matches the given power or if we reached the next-to-last of the array
    if (!equalFound && (idxLeft < _size - 1)) {

        // linear interpolation between the left and right value
        auto const& powLeft = _realPower[idxLeft];
        auto const& powRight = _realPower[idxLeft + 1];

        // safety check to avoid division by zero and use of invalid values
        if ( powLeft < powRight) {
            auto m = 1.0f / (powRight - powLeft);
            limit = limit + m * (fPower - powLeft);
            if (limit < 0.0f) { limit = 0.0f; }
            if (limit > 100.0f) { limit = 100.0f; }
        }
        // else: we have identical power values, so we cannot interpolate and just use the left limit
    }
    limit = roundf(limit * 10.0f) / 10.0f; // round to 1 decimal place

    DTU_LOGD("given power: %uW, calculated limit: %0.1f%%", power, limit);
    return limit;
}


/*
 * update the flicker zone (FZ) observation for the given power and limit
 * the FZ is observed between indexToLimit(0) and indexToLimit(_sizeFZ - 1)
 * returns true if the limit is within the protection zone
 */
bool InverterATF::checkFZ(float const power, float const limit) {

    if ((limit < indexToLimit(0)) || (limit > indexToLimit(_sizeFZ - 1))) {
        return isLimitProtected(limit);
    }

    auto idx = limitToIndex(limit);

    // if the minimum FZ value is not set, initialize it with the current power
    if (_minFZ[idx] == 0.0f) {
        _minFZ[idx] = power;
        _maxFZ[idx] = 0.0f;
        return isLimitProtected(limit); // just one value set, cannot determine range yet
    }

    // if the minimum FZ value is set but the maximum is not, we try to determine the maximum based on the current power
    if (_maxFZ[idx] == 0.0f) {

        if (power >= (_minFZ[idx] + _minDiffFZ)) {
            _maxFZ[idx] = power;
        }
        else if (power <= (_minFZ[idx] - _minDiffFZ)) {
            _maxFZ[idx] = _minFZ[idx];
            _minFZ[idx] = power;
        }
        else {
            // the current power is not sufficiently different from the existing minimum, so we just average it
            _minFZ[idx] = (_minFZ[idx] + power) / 2.0f;
            return isLimitProtected(limit); // just one value set, cannot determine range yet
        }
    } else {

        // if both minimum and maximum FZ values are set, we adjust them based on the current power
        // the slowly reduction of the other value helps to repair wrong or no longer valid values
        auto min = std::abs(_minFZ[idx] - power);
        auto max = std::abs(_maxFZ[idx] - power);
        if ( min < max) {
            _minFZ[idx] = (_minFZ[idx] + power) / 2.0f;
            _maxFZ[idx] = _maxFZ[idx] * (1.0f - REDUCTION_FZ);
        } else {
            _maxFZ[idx] = (_maxFZ[idx] + power) / 2.0f;
            _minFZ[idx] = _minFZ[idx] * (1.0f + REDUCTION_FZ);
        }
    }

    // check if the difference is too narrow and reset if necessary
    if ((std::abs(_maxFZ[idx] - _minFZ[idx])) < (_minDiffFZ)) {
        _minFZ[idx] = _maxFZ[idx] = 0.0f;
    }

    // find the lower and the upper bound of the FZ range
    _lowerIdxFZ = _upperIdxFZ = 0;
    for (auto i = 0; i < _sizeFZ; ++i) {
        if ((_minFZ[i] != 0.0f) && (_maxFZ[i] != 0.0f)) {
            _lowerIdxFZ = i;
            break;
        }
    }
    for (auto i = _sizeFZ - 1; i >= 0; --i) {
        if ((_minFZ[i] != 0.0f) && (_maxFZ[i] != 0.0f)) {
            _upperIdxFZ = i;
            break;
        }
    }

    // set the active flag if both bounds are valid
    _activeFZ = hasActiveFZ();

    return isLimitProtected(limit);
}


/*
 * reset the flicker zone data
 */
void InverterATF::resetFZ() {
    std::fill_n(_minFZ, _sizeFZ, 0.0f);
    std::fill_n(_maxFZ, _sizeFZ, 0.0f);
    _lowerIdxFZ = _upperIdxFZ = 0;
    _activeFZ = false;
}


/*
 * check if there is an active flicker zone
 */
bool InverterATF::hasActiveFZ() const {
    return (_minFZ[_lowerIdxFZ] != 0.0f) && (_maxFZ[_lowerIdxFZ] != 0.0f)
        && (_minFZ[_upperIdxFZ] != 0.0f) && (_maxFZ[_upperIdxFZ] != 0.0f)
        && (_minFZ[_lowerIdxFZ] < _maxFZ[_upperIdxFZ]);
}


/*
 * check if the given limit is inside the protected zone
 * flicker zone: 14.4% - 14.8% -> protected zone: 14.1% - 14.9%
 * flicker zone: 14.4% - 15.0% -> protected zone: 14.1% - 15.9%
 * flicker zone: 14.4% - 15.2% -> protected zone: 14.1% - 15.9%
 * flicker zone: 15.0% - 15.0% -> protected zone: 14.1% - 15.9%
 * flicker zone: 15.2% - 15.3% -> protected zone: 15.1% - 15.9%
 */
bool InverterATF::isLimitProtected(float const limit) const {
    return _activeFZ && (limit > ceilf(indexToLimit(_lowerIdxFZ)) - 1.0f &&
        limit < truncf(indexToLimit(_upperIdxFZ)) + 1.0f);
}


/*
 * serialize the ATF data array into the runtime file
 */
void InverterATF::serializeRT(JsonObject root) const {

    if (!_ready.load()) { return; } // if ATF is not active, we do not store any data

    std::shared_lock<std::shared_mutex> slock(_mutex);
    if (_realPower == nullptr || _state == InitState::RUNTIME_PENDING) { return; }

    // Validate the complete rounded table before replacing the saved runtime data.
    std::array<float, _size> serialized;
    float previous = 0.0f;
    for (auto idx = 0; idx < _size; ++idx) {
        auto const [minPower, maxPower] = getPowerBounds(idx);
        if (!std::isfinite(_realPower[idx])) {
            DTU_LOGW("invalid ATF table value at index %u, skipping runtime write", idx);
            return;
        }
        // Round in tenths of a watt, adjusting inward if rounding crosses a bound.
        float rounded = roundf(std::clamp(_realPower[idx], minPower, maxPower) * 10.0f);
        if (rounded / 10.0f < minPower) { ++rounded; }
        if (rounded / 10.0f > maxPower) { --rounded; }
        float value = rounded / 10.0f;
        // A narrow range may have no valid tenth; the saved table must also remain monotonic.
        if (value < minPower || value > maxPower || value < previous) {
            DTU_LOGW("cannot serialize ATF table within bounds at index %u", idx);
            return;
        }
        serialized[idx] = value;
        previous = value;
    }

    JsonObject obj = root[getIdRT()].to<JsonObject>();
    JsonArray data = obj[DATA].to<JsonArray>();
    for (float value : serialized) { data.add(value); }

    // serialize the FZ data
    data = obj[FZ_DATA].to<JsonArray>();
    for (auto idxFZ = 0; idxFZ < 2; ++idxFZ) {
        auto index = (0 == idxFZ) ? _lowerIdxFZ : _upperIdxFZ;
        data.add(indexToLimit(index));
        data.add(roundf(_minFZ[index] * 10.0f) / 10.0f);
        data.add(roundf(_maxFZ[index] * 10.0f) / 10.0f);
    }
}


/*
 * deserialize ATF data array from the runtime file
 */
void InverterATF::deserializeRT(JsonObject obj) {

    if (!_ready.load()) { return; } // if ATF is not active, we do not load any data

    std::unique_lock<std::shared_mutex> ulock(_mutex);
    if (_realPower == nullptr) { return; }

    if ((_state == InitState::RTD_INIT) || (_state == InitState::CACHE_INIT)) { return; } // already initialized

    // A missing entry still completes the restore attempt.
    if (_state == InitState::RUNTIME_PENDING) { _state = InitState::DEFAULT_INIT; }
    if (obj.isNull()) { return; }

    // if the data from the runtime file does not exist or the size is not identical,
    // then we do not copy any values and keep the initialization values
    JsonArray data = obj[DATA];
    bool validATFData = (data.size() == _size);

    if (validATFData) {
        float previous = 0.0f;
        auto idx = 0;
        for (JsonVariantConst value : data) {
            float current = value.as<float>();
            if (!std::isfinite(current) || (!rangeCheck(idx, current, false)) || (previous > current)) {
                validATFData = false;
                break;
            }
            _realPower[idx] = current;
            previous = current;
            ++idx;
        }
        _cache = { 0, 0.0f };
        _state = InitState::RTD_INIT;
    }

    if (!validATFData) {
        DTU_LOGW("invalid ATF runtime data, using default values");
        resetATF();
        _state = InitState::DEFAULT_INIT;
        return;
    }

    // deserialize the FZ data
    auto fzValue = obj[FZ_DATA];
    JsonArrayConst fzData = fzValue.as<JsonArrayConst>();
    bool validFZData = fzValue.is<JsonArray>() && (fzData.size() == 6);
    if (validFZData) {
        for (JsonVariantConst value : fzData) {
            if (!value.is<float>() || !std::isfinite(value.as<float>())) {
                validFZData = false;
                break;
            }
        }
    }

    if (validFZData) {
        auto const minLimit = indexToLimit(0);
        auto const maxLimit = indexToLimit(_sizeFZ - 1);
        for (auto idx = 0; idx < 2; ++idx) {
            float limit = fzData[idx * 3].as<float>();
            float min = fzData[idx * 3 + 1].as<float>();
            float max = fzData[idx * 3 + 2].as<float>();
            if ((limit >= minLimit) && (limit <= maxLimit) && rangeCheck(limit, min, false) && rangeCheck(limit, max, false)) {
                if (0 == idx) {
                    _lowerIdxFZ = limitToIndex(limit);
                    _minFZ[_lowerIdxFZ] = min;
                    _maxFZ[_lowerIdxFZ] = max;
                } else {
                    _upperIdxFZ = limitToIndex(limit);
                    _minFZ[_upperIdxFZ] = min;
                    _maxFZ[_upperIdxFZ] = max;
                }
            } else {
                validFZData = false;
                break;
            }
        }

        if ((_lowerIdxFZ > _upperIdxFZ) || (_minFZ[_lowerIdxFZ] >= _maxFZ[_lowerIdxFZ]) || (_minFZ[_upperIdxFZ] >= _maxFZ[_upperIdxFZ])) {
            validFZData = false;
        }
    }

    if (!validFZData) {
        if (!fzValue.isNull()) {
            DTU_LOGW("invalid ATF flicker zone runtime data, using default values");
        }
        resetFZ();
        return;
    }

    _activeFZ = hasActiveFZ();
}


/*
 * convert the serial to String
 */
String InverterATF::makeSerialString(uint64_t serial) {
    char string[32];
    snprintf(string, sizeof(string), "%0x%08x",
    static_cast<uint32_t>((serial >> 32) & 0xFFFFFFFF),
    static_cast<uint32_t>(serial & 0xFFFFFFFF));
    return String(string);
}


/*
 * print the ATF report
 */
void InverterATF::printATFReport(void) const {

    if (!_ready.load()) { return; }

    std::shared_lock<std::shared_mutex> slock(_mutex);
    if (_realPower == nullptr) { return; }

    DTU_LOGI("");
    DTU_LOGI("------------------------- ATF Report --------------------------");
    DTU_LOGI("Inverter name: %s, Nominal power: %uW", _serialPrefix, _nomInvPower);
    DTU_LOGI("Data source: Initialized by %s values", (_state == InitState::RTD_INIT) ? "runtime" :
        (_state == InitState::CACHE_INIT) ? "cache" :
        (_state == InitState::RUNTIME_PENDING) ? "default (runtime read pending)" : "default");
    DTU_LOGI("Data safety range faults: %u, Last fault: %uW (Min: %uW, Max: %uW, Limit: %0.1f%%)",
        _faultCounter, _faultPower, _faultPowerMin, _faultPowerMax, _faultLimit);

    bool error = false;
    for (auto idx = 1; idx < _size; ++idx) {
        if (_realPower[idx-1] > _realPower[idx]) { error = true; break; }
    }
    DTU_LOGI("Data array increasing: %s", error ? "No" : "Yes");

    // search for biggest difference between real power values and their expected linear progression
    float maxDifferenceWatt = 0.0f;
    auto maxDiffLimit = 0;
    for (auto idx = 1; idx < _size; ++idx) {
        float expected = static_cast<float>(idx) / (_size - 1) * _nomInvPower;
        float difference = std::abs(_realPower[idx] - expected);
        if (difference > maxDifferenceWatt) {
            maxDifferenceWatt = difference;
            maxDiffLimit = idx;
        }
    }
    DTU_LOGI("Maximum deviation ATF <-> Linear: %0.1fW (Limit: %u%%)", maxDifferenceWatt, maxDiffLimit);

    if (!_activeFZ) {
        DTU_LOGI("Flicker zone detected: No");
    } else {
        DTU_LOGI("Flicker zone detected: Yes (%0.1f%% - %0.1f%%)", indexToLimit(_lowerIdxFZ), indexToLimit(_upperIdxFZ));
    }
    DTU_LOGI("Flicker zone minimum power difference: %0.1fW", _minDiffFZ);

    // show ATF data details only if verbose logging is enabled
    DTU_LOGV("");
    DTU_LOGV("ATF data details");
    size_t constexpr kATFColumnWidth = 5;
    size_t constexpr kATFColumnMaxNr = 20;
    size_t constexpr kATFRowMaxNr = 5;
    size_t constexpr kATFBufferSize = kATFColumnMaxNr * kATFColumnWidth + 10;
    char cBuffer[kATFBufferSize];

    for (auto row = 0; row < kATFRowMaxNr; ++row) {
        for (auto kind = 0; kind < 2; ++kind) {
            char *cBuf = cBuffer;
            auto remaining = sizeof(cBuffer);
            for (auto idx = 1; idx <= kATFColumnMaxNr; ++idx) {
                auto globalIdx = row * kATFColumnMaxNr + idx;
                if (globalIdx >= _size) break;

                if (kind == 0) { snprintf(cBuf, remaining, "%4i%%", static_cast<int>(globalIdx)); } // Limit
                else { snprintf(cBuf, remaining, "%5.0f", _realPower[globalIdx]); } // Power

                cBuf += kATFColumnWidth;
                remaining -= kATFColumnWidth;
            }
            DTU_LOGV("%s", cBuffer);
        }
    }

    // show flicker zone details only if verbose logging is enabled
    DTU_LOGV("");
    DTU_LOGV("Flicker zone details");
    size_t constexpr kFZColumnWidth = 6;
    size_t constexpr kFZColumnMaxNr = 11;
    size_t constexpr kFZRowMaxNr = 2;
    size_t constexpr kFZBufferSize = kFZColumnMaxNr * kFZColumnWidth + 10;
    char cBufferFZ[kFZBufferSize];
    for (auto row = 0; row < kFZRowMaxNr; ++row) {
        for (auto kind = 0; kind < 3; ++kind) {
            char *cBuf = cBufferFZ;
            auto remaining = sizeof(cBufferFZ);
            for (auto idx = 0; idx < kFZColumnMaxNr; ++idx) {
                auto index = row * kFZColumnMaxNr + idx;
                if (index >= _sizeFZ) break;

                if (kind == 0) { snprintf(cBuf, remaining, "%5.1f%%", indexToLimit(index)); } // Limit
                else if (kind == 1) {
                    auto max = (_activeFZ && (index > _upperIdxFZ)) ? _minFZ[index] : _maxFZ[index];
                    snprintf(cBuf, remaining, "%6.1f", max);
                } // Maximum FZ value
                else if (kind == 2) {
                    auto min = (_activeFZ && (index > _upperIdxFZ)) ? 0.0f : _minFZ[index];
                    snprintf(cBuf, remaining, "%6.1f", min);
                } // Minimum FZ value

                cBuf += kFZColumnWidth;
                remaining -= kFZColumnWidth;
            }
            DTU_LOGV("%s", cBufferFZ);
        }
    }

    DTU_LOGI("---------------------------------------------------------------");
    DTU_LOGI("");
}
