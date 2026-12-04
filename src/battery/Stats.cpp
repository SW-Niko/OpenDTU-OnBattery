// SPDX-License-Identifier: GPL-2.0-or-later
#include <limits>
#include <battery/Stats.h>
#include <Configuration.h>
#include <MqttSettings.h>
#include "Utils.h"
#include <BatteryGuard.h>

namespace Batteries {

void Stats::setManufacturer(const String& m)
{
    String sanitized(m);
    for (int i = 0; i < sanitized.length(); i++) {
        char c = sanitized[i];
        if (c < 0x20 || c >= 0x80) {
            sanitized.remove(i); // Truncate string
            break;
        }
    }
    _oManufacturer = std::move(sanitized);
}

bool Stats::updateAvailable(uint32_t since) const
{
    if (_lastUpdate == 0) { return false; } // no data at all processed yet

    auto constexpr halfOfAllMillis = std::numeric_limits<uint32_t>::max() / 2;
    return (_lastUpdate - since) < halfOfAllMillis;
}

void Stats::getLiveViewData(JsonVariant& root) const
{
    String manufacturer = "unknown";
    if (_oManufacturer.has_value()) { manufacturer = *_oManufacturer; }

    root["manufacturer"] = manufacturer;
    if (!_serial.isEmpty()) {
        root["serial"] = _serial;
    }
    if (!_fwversion.isEmpty()) {
        root["fwversion"] = _fwversion;
    }
    if (!_hwversion.isEmpty()) {
        root["hwversion"] = _hwversion;
    }
    root["data_age"] = getAgeSeconds();
    root["max_age"] = getMaxAgeSeconds();

    if (isSoCValid()) {
        addLiveViewValue(root, "SoC", _soc, "%", _socPrecision);
    }

    auto days = getDaysSinceFullyCharged();
    if (days.has_value()) {
        addLiveViewValue(root, "fullyChargedDays", days.value(), "days", 0);
    }

    if (isVoltageValid()) {
        addLiveViewValue(root, "voltage", _voltage, "V", 2);
    }

    if (BatteryGuard.getOpenCircuitVoltage().has_value()) {
        addLiveViewValue(root, "openCircuitVoltage", BatteryGuard.getOpenCircuitVoltage().value(), "V", 2);
    }

    if (isCurrentValid()) {
        addLiveViewValue(root, "current", _current, "A", _currentPrecision);
    }

    if (isDischargeCurrentLimitValid()) {
        addLiveViewValue(root, "dischargeCurrentLimitation", _dischargeCurrentLimit, "A", 1);
    }

    if (isChargeCurrentLimitValid()) {
        addLiveViewValue(root, "chargeCurrentLimitation", _chargeCurrentLimit, "A", 1);
    }

    if (_fullChargeRequest.has_value()) {
        addLiveViewTextValue(root, "fullChargeRequest", *_fullChargeRequest ? "yes" : "no");
    }

    if (BatteryGuard.isCurrentCompensationEnabled()) {
        if (BatteryGuard.getCalculatedResistance().has_value()) {
            addLiveViewValue(root, "resistorCalculated", BatteryGuard.getCalculatedResistance().value() * 1000.0f, "mOhm", 1);
        } else {
            addLiveViewValue(root, "resistorConfigured", Configuration.get().BatteryGuard.InternalResistance, "mOhm", 1);
        }
    }

    if (getNominalCapacity().has_value()) {
        addLiveViewValue(root, "nominalCapacity", *getNominalCapacity(), "Ah", 0);
    }

    if (getNominalVoltage().has_value()) {
        addLiveViewValue(root, "nominalVoltage", *getNominalVoltage(), "V", 2);
    }

    root["showIssues"] = supportsAlarmsAndWarnings();
}

void Stats::mqttLoop()
{
    auto& config = Configuration.get();

    if (!MqttSettings.getConnected()
            || (millis() - _lastMqttPublish) < (config.Mqtt.PublishInterval * 1000)) {
        return;
    }

    mqttPublish();

    _lastMqttPublish = millis();
}

uint32_t Stats::getMqttFullPublishIntervalMs() const
{
    auto& config = Configuration.get();

    // this is the default interval, see mqttLoop(). mqttPublish()
    // implementations in derived classes may choose to publish some values
    // with a lower frequency and hence implement this method with a different
    // return value.
    return config.Mqtt.PublishInterval * 1000;
}

void Stats::mqttPublish() const
{
    if (_oManufacturer.has_value()) {
        MqttSettings.publish("battery/manufacturer", *_oManufacturer);
    }

    MqttSettings.publish("battery/dataAge", String(getAgeSeconds()));

    if (isSoCValid()) {
        MqttSettings.publish("battery/stateOfCharge", String(_soc));
    }

    if (isVoltageValid()) {
        MqttSettings.publish("battery/voltage", String(_voltage));
    }

    if (BatteryGuard.getOpenCircuitVoltage().has_value()) {
        MqttSettings.publish("battery/open_circuit_voltage", String(BatteryGuard.getOpenCircuitVoltage().value()));
    }

    if (isCurrentValid()) {
        MqttSettings.publish("battery/current", String(_current));
    }

    if (isDischargeCurrentLimitValid()) {
        MqttSettings.publish("battery/settings/dischargeCurrentLimitation", String(_dischargeCurrentLimit));
    }

    if (isChargeCurrentLimitValid()) {
        MqttSettings.publish("battery/settings/chargeCurrentLimitation", String(_chargeCurrentLimit));
    }

    if (_fullChargeRequest.has_value()) {
        MqttSettings.publish("battery/charging/fullChargeRequest", String(*_fullChargeRequest));
    }

    if (BatteryGuard.getCalculatedResistance().has_value()) {
        MqttSettings.publish("battery/calculated_resistance", String(BatteryGuard.getCalculatedResistance().value()));
    }

    if (getNominalCapacity().has_value()) {
        MqttSettings.publish("battery/nominalCapacity", String(*getNominalCapacity()));
    }

    if (getNominalVoltage().has_value()) {
        MqttSettings.publish("battery/nominalVoltage", String(*getNominalVoltage()));
    }
}

/*
 * Returns the nominal capacity of the battery, preferring a value reported by the battery itself (if available),
 * but falling back to a user-configured value if not. If neither is available, returns std::nullopt.
*/
std::optional<float> Stats::getNominalCapacity() const {
    std::optional<float> capacity = std::nullopt;

    if (_nominalCapacity > 0) {
        capacity = _nominalCapacity;
    } else if (Configuration.get().Battery.NominalCapacity > 0) {
        capacity = Configuration.get().Battery.NominalCapacity;
    }
    return capacity;
}

/*
 * Returns the nominal voltage of the battery, preferring a value reported by the battery itself (if available),
 * but falling back to a user-configured value if not. If neither is available, returns std::nullopt.
*/
std::optional<float> Stats::getNominalVoltage() const {
    std::optional<float> voltage = std::nullopt;

    if (_nominalVoltage > 0) {
        voltage = _nominalVoltage;
    } else if (Configuration.get().Battery.NominalVoltage > 0) {
        voltage = Configuration.get().Battery.NominalVoltage;
    }
    return voltage;
}

std::optional<uint16_t> Stats::getDaysSinceFullyCharged(void) const
{
    time_t nowTime;
    if (!_oFullyChargedEpoch.has_value() || !Utils::getEpoch(&nowTime, 5)) {
        return std::nullopt;
    }

    tm fullDate{};
    tm currentDate{};
    if (localtime_r(&_oFullyChargedEpoch.value(), &fullDate) == nullptr ||
        localtime_r(&nowTime, &currentDate) == nullptr) {
        return std::nullopt;
    }

    // Count calendar days in local time; elapsed seconds can vary across daylight-saving changes.
    auto daysBeforeYear = [](int year) {
        int64_t previousYear = static_cast<int64_t>(year) - 1;
        return 365 * previousYear + previousYear / 4 - previousYear / 100 + previousYear / 400;
    };

    int64_t fullDay = daysBeforeYear(fullDate.tm_year + 1900) + fullDate.tm_yday;
    int64_t currentDay = daysBeforeYear(currentDate.tm_year + 1900) + currentDate.tm_yday;
    int64_t daysSinceFull = currentDay - fullDay;
    if ((daysSinceFull < 0) || (daysSinceFull > std::numeric_limits<uint16_t>::max())) {
        return std::nullopt;
    }

    return static_cast<uint16_t>(daysSinceFull);
}

void Stats::setFullyChargedEpoch(std::optional<time_t> full)
{
    // we only set the fully charged epoch from runtime if we haven't already set it
    // and we have a valid value
    if (!_dataFromRuntimeProcessed && full.has_value() && !_oFullyChargedEpoch.has_value()) {
        _oFullyChargedEpoch = full;
    }
    _dataFromRuntimeProcessed = true;
}

void Stats::checkFullyChargedEpoch(void)
{
    if (!isSoCValid()) { return; } // fast exit if SoC is not supported or not available
    if (_lastSoCFullEpochUpdate == _lastUpdate) { return; } // fast exit from already processed values

    time_t nowEpoch;
    if (!Utils::getEpoch(&nowEpoch, 0)) { return; } // we need a valid epoch to proceed

    _lastSoCFullEpochUpdate = _lastUpdate;
    if (_oFullyChargedEpoch.has_value()) {

        // the goal is to record the time when we reach 100% SoC, to record the time as long as we have 100% SoC,
        // and to maintain the time until we reach 100% SoC again.
        if ((getSoCAgeSeconds() <= 60) && (getSoC() >= 100.0f) && (nowEpoch > _oFullyChargedEpoch.value())) {
            _oFullyChargedEpoch = nowEpoch;
        }
    } else {

        // if the epoch is still unset after receiving data from the runtime file, set it to the current epoch
        // as fallback to avoid waiting until the next 100% SoC to set the epoch
        // yes, the epoch is incorrect in this case, but it is useful for the initial setup and high level functions
        if (_dataFromRuntimeProcessed) {
            _oFullyChargedEpoch = nowEpoch;
        }
    }
}

} // namespace Batteries
