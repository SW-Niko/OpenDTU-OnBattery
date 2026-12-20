// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2022 Thomas Basler and others
 */

#include <battery/Controller.h>
#include <battery/Stats.h>
#include <powermeter/Controller.h>
#include "PowerLimiter.h"
#include "Configuration.h"
#include "MqttSettings.h"
#include "NetworkSettings.h"
#include <gridcharger/Controller.h>
#include <solarcharger/Controller.h>
#include <ctime>
#include <cmath>
#include <limits>
#include <frozen/map.h>
#include "SunPosition.h"
#include <LogHelper.h>
#include "Utils.h"
#include "RuntimeData.h"
#include <esp_system.h>
#include "BatteryGuard.h"
#include "SurplusPower.h"

#undef TAG
static const char* TAG = "dynamicPowerLimiter";
static const char* SUBTAG = "Controller";

// runtime data keys
static constexpr const char* FROM_START = "battery_from_start";
static constexpr const char* ONE_STOP_PER_NIGHT_DONE = "battery_one_stop_per_night_done";

static auto sBatteryPoweredFilter = [](PowerLimiterInverter const& inv) {
    return inv.isBatteryPowered();
};

static const char sBatteryPoweredExpression[] = "battery-powered";

static auto sSolarPoweredFilter = [](PowerLimiterInverter const& inv) {
    return inv.isSolarPowered();
};

static const char sSolarPoweredExpression[] = "solar-powered";

static auto sSmartBufferPoweredFilter = [](PowerLimiterInverter const& inv) {
    return inv.isSmartBufferPowered();
};

static const char sSmartBufferPoweredExpression[] = "smart-buffer-powered";

PowerLimiterClass PowerLimiter;

void PowerLimiterClass::init(Scheduler& scheduler)
{
    scheduler.addTask(_loopTask);
    _loopTask.setCallback(std::bind(&PowerLimiterClass::loop, this));
    _loopTask.setIterations(TASK_FOREVER);
    _loopTask.enable();

    Runtime.registerProvider(this); // register for read on startup
}

frozen::string const& PowerLimiterClass::getStatusText(PowerLimiterClass::Status status) const
{
    static const frozen::string missing = "programmer error: missing status text";

    static const frozen::map<Status, frozen::string, 12> texts = {
        { Status::Initializing, "initializing (should not see me)" },
        { Status::DisabledByConfig, "disabled by configuration" },
        { Status::DisabledByMqtt, "disabled by MQTT" },
        { Status::WaitingForValidTimestamp, "waiting for valid date and time to be available" },
        { Status::PowerMeterPending, "waiting for sufficiently recent power meter reading" },
        { Status::InverterInvalid, "invalid inverter selection/configuration" },
        { Status::InverterCmdPending, "waiting for a start/stop/restart/limit command to complete" },
        { Status::ConfigReload, "reloading DPL configuration" },
        { Status::InverterStatsPending, "waiting for sufficiently recent inverter data" },
        { Status::UnconditionalSolarPassthrough, "unconditionally passing through all solar power (MQTT override)" },
        { Status::Stable, "the system is stable, the last power limit is still valid" },
        { Status::DevicesPending, "waiting for devices to be ready after startup" }
    };

    auto iter = texts.find(status);
    if (iter == texts.end()) { return missing; }

    return iter->second;
}

void PowerLimiterClass::announceStatus(PowerLimiterClass::Status status)
{
    // this method is called with high frequency. print the status text if
    // the status changed since we last printed the text of another one.
    // otherwise repeat the info with a fixed interval.
    if (_lastStatus == status && millis() < _lastStatusPrinted + 10 * 1000) { return; }

    // after announcing once that the DPL is disabled by configuration, it
    // should just be silent while it is disabled.
    if (status == Status::DisabledByConfig && _lastStatus == status) { return; }

    DTU_LOGI("%s", getStatusText(status).data());

    _lastStatus = status;
    _lastStatusPrinted = millis();
}

void PowerLimiterClass::reloadConfig()
{
    // lock the inverters deque to safely access the inverters
    // because the web-UI may access the inverters deque, we use a mutex to protect it
    std::lock_guard<std::mutex> lock(_dplMutex);

    auto const& config = Configuration.get();

    // handle the ATF cache before the outdated inverters are retired and removed from the system
    // this allows to preserve the ATF data for inverters, so it can be restored later if needed
    handleATFCache();

    if (!config.PowerLimiter.Enabled || Mode::Disabled == _mode) {
        _retirees.insert(
            _retirees.end(),
            std::make_move_iterator(_inverters.begin()),
            std::make_move_iterator(_inverters.end())
        );

        _inverters.clear();

        _reloadConfigFlag = false;
        return;
    }

    auto iter = _inverters.begin();
    while (iter != _inverters.end()) {
        bool stillGoverned = false;

        for (size_t i = 0; i < INV_MAX_COUNT; ++i) {
            auto const& inv = config.PowerLimiter.Inverters[i];
            if (inv.Serial == 0ULL) { break; }
            stillGoverned = inv.Serial == (*iter)->getSerial() && inv.IsGoverned;
            if (stillGoverned) { break; }
        }

        if (!stillGoverned) {
            _retirees.push_back(std::move(*iter));
        }

        iter = _inverters.erase(iter);
    }

    for (size_t i = 0; i < INV_MAX_COUNT; ++i) {
        auto const& invConfig = config.PowerLimiter.Inverters[i];

        if (invConfig.Serial == 0ULL) { break; }

        if (!invConfig.IsGoverned) { continue; }

        auto upInv = PowerLimiterInverter::create(invConfig);
        if (upInv) { _inverters.push_back(std::move(upInv)); }
    }

    calcNextInverterRestart();

    _devicesReadyAfterStartup = false;
    _initATFDone = initATFAll(); // check if ATF can be initialized from the cache
    _reloadConfigFlag = false;
}

void PowerLimiterClass::loop()
{
    auto const& config = Configuration.get();

    // we know that the Hoymiles library refuses to send any message to any
    // inverter until the system has valid time information. until then we can
    // do nothing, not even shutdown the inverter.
    struct tm timeinfo;
    if (!getLocalTime(&timeinfo, 5)) {
        return announceStatus(Status::WaitingForValidTimestamp);
    }

    // take care that the last requested power
    // limits and power states are actually reached
    if (updateInverters()) {
        return announceStatus(Status::InverterCmdPending);
    }

    if (_reloadConfigFlag) {
        reloadConfig();
        return announceStatus(Status::ConfigReload);
    }

    // if the 'recharge helper' is in start state (system startup or configuration update)
    // we have to recalculate the thresholds before we use them inside the DPL loop.
    if (BatteryGuard.isRechargeHelperInStateStart()) {
        BatteryGuard.calculateRechargeHelper();
    }

    if (!config.PowerLimiter.Enabled) {
        return announceStatus(Status::DisabledByConfig);
    }

    if (Mode::Disabled == _mode) {
        return announceStatus(Status::DisabledByMqtt);
    }

    if (_inverters.empty()) {
        return announceStatus(Status::InverterInvalid);
    }

    uint32_t latestInverterStats = 0;

    for (auto const& upInv : _inverters) {
        // in particular, we don't want to wait for stats from inverters that
        // are not eligible because they are (currently) unreachable. this is
        // fine as we ignore them throughout the DPL loop if they are not eligible.
        if (!upInv->isEligible()) { continue; }

        auto oStatsMillis = upInv->getLatestStatsMillis();
        if (!oStatsMillis) {
            return announceStatus(Status::InverterStatsPending);
        }

        latestInverterStats = std::max(*oStatsMillis, latestInverterStats);
    }

    // we do this here because we need inverter max power info to initialize the ATF data
    if (!_initATFDone) { _initATFDone = initATFAll(); }

    // note that we can only perform unconditional full solar-passthrough or any
    // calculation at all after surviving the loop above, which ensures that we
    // have inverter stats more recent than their respective last update command
    if (Mode::UnconditionalFullSolarPassthrough == _mode) {
        return unconditionalFullSolarPassthrough();
    }

    // if the power meter is being used, i.e., if its data is valid, we want to
    // wait for a new reading after adjusting the inverter limit. otherwise, we
    // proceed as we will use a fallback limit independent of the power meter.
    // the power meter reading is expected to be at most a settling time (default 2 sec)
    // old when it arrives. this can be the case for readings provided by networked meter
    // readers, where a packet needs to travel through the network for some
    // time after the actual measurement was done by the reader.
    if (PowerMeter.isDataValid() && PowerMeter.getLastUpdate() <= (latestInverterStats + PowerMeter.getSettlingTime())) {
        return announceStatus(Status::PowerMeterPending);
    }

    // we check if configured devices are ready after startup to ensure that the system can proceed
    // with correct power regulation calculations and to avoid using fallback values prematurely
    if (!areDevicesReadyAfterStartup()) {
        return announceStatus(Status::DevicesPending);
    }

    // since _lastCalculation and _calculationBackoffMs are initialized to
    // zero, this test is passed the first time the condition is checked.
    // to improve responsiveness, we ignore the backoff time if the change of the power consumption
    // is sufficient high enough to do a complete recalculation immediately.
    if (!isConsumptionPowerChangeSufficient() && ((millis() - _lastCalculation) < _calculationBackoffMs)) {
        return announceStatus(Status::Stable);
    }

    auto autoRestartInverters = [this]() -> void {
        if (!_nextInverterRestart.first) { return; } // no automatic restarts

        auto constexpr halfOfAllMillis = std::numeric_limits<uint32_t>::max() / 2;
        auto diff = _nextInverterRestart.second - millis();
        if (diff < halfOfAllMillis) { return; }

        for (auto& upInv : _inverters) {
            if (!upInv->isSolarPowered()) {
                DTU_LOGI("sending restart command to inverter %s", upInv->getSerialStr());
                upInv->restart();
            }
        }

        calcNextInverterRestart();
    };

    autoRestartInverters();

    auto getBatteryState = [this,&config]() -> BatteryState {

        // State machine for the battery
        // Conditions:          we use 'Below Stop Threshold', 'Above Start Threshold', 'Solar-Passthrough', 'Use Battery at night',
        //                      'Night/Day' and 'From which direction did we enter the stop-start zone' to determine the state.
        //
        // states               description
        // --------------------------------------------------------------------------------------------------------------------------------
        // STOP:                we must stop the inverter, because the battery is below the stop threshold
        // NO_DISCHARGE:        we can use the inverter, but we do not allow to discharge the battery, A requirement from 'Solar-Passthrough'
        // DISCHARGE_ALLOWED:   we can use the inverter and we allow discharging of the battery
        // DISCHARGE_NIGHT:     we can use the inverter and we allow discharging of a partial charged battery at night.
        //                      A requirement from 'Use Battery at night'
        //
        // Notes: The combination of 'Use Battery at night' and use of 'voltage thresholds' can leads to oscillation between the states
        // STOP and DISCHARGE_NIGHT. To avoid this problem, we allow only one transmission from STOP to DISCHARGE_NIGHT per night.
        // After a planned restart the state is restored from the runtime data. In case of a power-cycle, crash or
        // other unplanned reset, we accept that the inverter may start discharging at night once again.
        // Start-Up can be tricky, because data from the battery provider may not be available. As fallback we use the not very
        // accurate inverter voltage and this can lead to the wrong state.

        // check if we have a battery powered inverter
        if (!usesBatteryPoweredInverter()) { return BatteryState::STOP; }

        // the startup requires special handling, because the buffered information from the runtime data can be too old.
        // on this point we have all the necessary information to determine if the runtime data is valid and not older than one hour.
        if (_batteryStateSaveEpoch != 0) {
            time_t nowEpoch;
            if (!Utils::getEpoch(&nowEpoch, 1) || (nowEpoch < _batteryStateSaveEpoch)
                    || ((nowEpoch - _batteryStateSaveEpoch) > (60 * 60))) {
                _fromStart = _oneStopPerNightDone = false; // back to default state
            }
            _batteryStateSaveEpoch = 0; // mark the check as handled
        }

        // check the stop condition
        // if the battery guard is active and provides a valid stop result, we use it.
        // in any other case, we fall back to the DPL's own stop method.
        auto day = SunPosition.isDayPeriod();
        auto resultBatteryGuard = BatteryGuard.isStopThresholdReached(_batteryState == BatteryState::STOP);
        if (resultBatteryGuard.has_value() ? resultBatteryGuard.value() : isStopThresholdReached()) {
            _fromStart = false;
            _oneStopPerNightDone = day ? false : true;
            return BatteryState::STOP;
        }

        // check the start condition
        if (isStartThresholdReached()) {
            _fromStart = true;
            return BatteryState::DISCHARGE_ALLOWED;
        }

        // all of the following conditions mean that we are in the "stop-start zone",
        // and we must use the buffered information 'From which direction did we enter the stop-start zone'.

        // if we come from start we always allow discharging of the battery
        if (_fromStart) { return BatteryState::DISCHARGE_ALLOWED; }

        // if we reach this line we come from stop and have to consider the 'Solar-Passthrough' and the 'Use Battery at night' settings.
        auto solarPassThroughEnabled = isSolarPassThroughEnabled();
        auto isBatteryAlwaysUseAtNightEnabled = config.PowerLimiter.BatteryAlwaysUseAtNight;

        // When `Use Battery at night` is disabled or when its day, battery should not be discharged
        if (!isBatteryAlwaysUseAtNightEnabled || day) {
            _oneStopPerNightDone = false;

            // Only allow inverters to be active if we are in solar pass-through mode.
            // Otherwise we stop the battery inverters.
            if (solarPassThroughEnabled) { return BatteryState::NO_DISCHARGE; }
            return BatteryState::STOP;
         }

        // When `Use Battery at night` is enabled, and its night and we have already stopped the battery once per night, we keep the STOP state.
        // Otherwise we allow discharging of a partially charged battery.
        if (_oneStopPerNightDone) { return BatteryState::STOP; }
        return BatteryState::DISCHARGE_NIGHT;
    };

    auto getFullSolarPassthrough = [this,&config]() -> bool {
        // we use excessive solar power if solar-surplus is enabled or
        // full solar PT if general solar PT is enabled
        if ((!isSolarPassThroughEnabled() && !Surplus.isSurplusEnabled())
        || !isStartThresholdReached()
        || !BatteryGuard.isUseOfExcessiveSolarPowerAllowed()) { return false; }

        if (testThreshold(config.PowerLimiter.FullSolarPassThroughSoc,
                        config.PowerLimiter.FullSolarPassThroughStartVoltage,
                        [](float a, float b) -> bool { return a >= b; })) {
            return true;
        }

        if (testThreshold(config.PowerLimiter.FullSolarPassThroughSoc,
                        config.PowerLimiter.FullSolarPassThroughStopVoltage,
                        [](float a, float b) -> bool { return a < b; })) {
            return false;
        }

        return _fullSolarPassThroughActive;
    };

    auto getLoadCorrectedVoltage = [this,&config]() -> float {

        // use "open circuit voltage" if available
        auto oOpenCV = BatteryGuard.getOpenCircuitVoltage();
        if (oOpenCV) { return oOpenCV.value(); }

        // TODO(schlimmchen): use the battery's data if available,
        // i.e., the current drawn from the battery as reported by the battery.
        float acPower = getBatteryInvertersOutputAcWatts();
        float dcVoltage = getBatteryVoltage();

        if (dcVoltage <= 0.0) { return 0.0; }

        return dcVoltage + (acPower * config.PowerLimiter.VoltageLoadCorrectionFactor);
    };

    _loadCorrectedVoltage = getLoadCorrectedVoltage();
    _batteryState = getBatteryState();
    _fullSolarPassThroughActive = getFullSolarPassthrough();

    DTU_LOGD("up %lu s, it is %s, next inverter restart at %d s (set to %d)",
            millis()/1000,
            (SunPosition.isDayPeriod()?"day":"night"),
            _nextInverterRestart.second/1000,
            config.PowerLimiter.RestartHour);

    if (usesBatteryPoweredInverter()) {
        DTU_LOGD("battery interface %sabled, SoC %.1f %% (%s), age %u s (%s)",
                (config.Battery.Enabled?"en":"dis"),
                Battery.getStats()->getSoC(),
                (config.PowerLimiter.IgnoreSoc?"ignored":"used"),
                Battery.getStats()->getSoCAgeSeconds(),
                (Battery.getStats()->isSoCValid()?"valid":"stale"));

        auto dcVoltage = getBatteryVoltage(true/*log voltages only once per DPL loop*/);
        DTU_LOGD("battery voltage %.2f V, load-corrected voltage %.2f V @ %.0f W, factor %.5f 1/A",
                dcVoltage, _loadCorrectedVoltage,
                getBatteryInvertersOutputAcWatts(),
                config.PowerLimiter.VoltageLoadCorrectionFactor);

        DTU_LOGD("battery voltage %.2f V, open-circuit voltage %.2f V, dc-pulse-resistance %.5f Ohm",
                dcVoltage, BatteryGuard.getOpenCircuitVoltage().value_or(0.0f),
                BatteryGuard.getResistance().value_or(0.0f));

        DTU_LOGD("battery discharge %s, start %.2f V or %.1f %%, stop %.2f V or %.1f %%",
                (((_batteryState == BatteryState::DISCHARGE_ALLOWED) || (_batteryState == BatteryState::DISCHARGE_NIGHT))?"allowed":
                (_batteryState == BatteryState::NO_DISCHARGE)?"restricted":"stopped"),
                getPriorityVoltageStartThreshold(),
                getPrioritySoCStartThreshold(),
                getPriorityVoltageStopThreshold(),
                getPrioritySoCStopThreshold());

        if (isSolarPassThroughEnabled()) {
            DTU_LOGD("full solar-passthrough %s, start %.2f V or %u %%, stop %.2f V",
                    (isFullSolarPassthroughActive()?"active":"dormant"),
                    config.PowerLimiter.FullSolarPassThroughStartVoltage,
                    config.PowerLimiter.FullSolarPassThroughSoc,
                    config.PowerLimiter.FullSolarPassThroughStopVoltage);
        }

        DTU_LOGD("start %sreached, stop %sreached, solar-passthrough %sabled, use at night %sabled and %s",
                (isStartThresholdReached()?"":"NOT "),
                (isStopThresholdReached()?"":"NOT "),
                (isSolarPassThroughEnabled()?"en":"dis"),
                (config.PowerLimiter.BatteryAlwaysUseAtNight?"en":"dis"),
                ((_batteryState == BatteryState::DISCHARGE_NIGHT)?"active":"dormant"));

        DTU_LOGD("total max AC power is %u W, conduction losses are %u %%",
            config.PowerLimiter.TotalUpperPowerLimit,
            config.PowerLimiter.ConductionLosses);
    }

    updateATFAllData();

    uint16_t inverterTotalPower = calcTargetOutput();

    auto totalAllowance = config.PowerLimiter.TotalUpperPowerLimit;
    inverterTotalPower = std::min(inverterTotalPower, totalAllowance);

    auto coveredBySolar = updateInverterLimits(inverterTotalPower, sSolarPoweredFilter, sSolarPoweredExpression);
    auto remainingAfterSolar = (inverterTotalPower >= coveredBySolar) ? inverterTotalPower - coveredBySolar : 0;

    // power limit from the 'Recharge Helper'
    auto afterRechargeHelper = BatteryGuard.calculatePowerLimitSmartBuffer(remainingAfterSolar);
    if (afterRechargeHelper < remainingAfterSolar) { DTU_LOGD("AC power limit by Recharge Helper is %u W", afterRechargeHelper); }

    auto coveredBySmartBuffer = updateInverterLimits(afterRechargeHelper, sSmartBufferPoweredFilter, sSmartBufferPoweredExpression);
    auto remainingAfterSmartBuffer = (remainingAfterSolar >= coveredBySmartBuffer) ? remainingAfterSolar - coveredBySmartBuffer : 0;
    auto powerBusUsage = calcPowerBusUsage(remainingAfterSmartBuffer);

    // power limit from the 'Stop-Voltage Limiter' or 'Recharge Helper'
    auto powerBatteryGuard = BatteryGuard.calculatePowerLimit(powerBusUsage, getBatteryInvertersOutputAcWatts(), latestInverterStats);
    if (powerBatteryGuard < powerBusUsage) { DTU_LOGD("AC power limit by Battery Guard is %u W", powerBatteryGuard); }

    auto coveredByBattery = updateInverterLimits(powerBatteryGuard, sBatteryPoweredFilter, sBatteryPoweredExpression);

    for (auto const &upInv : _inverters) { upInv->debug(); }

    _lastExpectedInverterOutput = coveredBySolar + coveredBySmartBuffer + coveredByBattery;

    bool limitUpdated = updateInverters();

    _lastCalculation = millis();

    if (!limitUpdated) {
        // increase polling backoff if system seems to be stable
        _calculationBackoffMs = std::min<uint32_t>(1024, _calculationBackoffMs * 2);
        return announceStatus(Status::Stable);
    }

    _calculationBackoffMs = _calculationBackoffMsDefault;
}

std::pair<float, char const*> PowerLimiterClass::getInverterDcVoltage() const
{
    auto const& config = Configuration.get();

    auto iter = _inverters.cbegin();
    while(iter != _inverters.cend()) {
        if ((*iter)->getSerial() == config.PowerLimiter.InverterSerialForDcVoltage) {
            break;
        }
        ++iter;
    }

    auto voltage = -1.0;

    if (iter == _inverters.cend()) {
        return { voltage, "<unknown>" };
    }

    if ((*iter)->isReachable()) {
        voltage = (*iter)->getDcVoltage(config.PowerLimiter.InverterChannelIdForDcVoltage);
    }

    return { voltage, (*iter)->getSerialStr() };
}

/**
 * determines the battery's voltage, trying multiple data providers. the most
 * accurate data is expected to be delivered by a BMS, if it's available. more
 * accurate and more recent than the inverter's voltage reading is the volage
 * at the charge controller's output, if it's available. only as a fallback
 * the voltage reported by the inverter is used.
 */
float PowerLimiterClass::getBatteryVoltage(bool log) const {
    auto const& config = Configuration.get();

    float res = 0;

    auto inverter = getInverterDcVoltage();
    if (inverter.first > 0) { res = inverter.first; }

    float chargeControllerVoltage = -1;

    auto chargerOutputVoltage = SolarCharger.getStats()->getOutputVoltage();
    if (chargerOutputVoltage) {
        res = chargeControllerVoltage = *chargerOutputVoltage;
    }

    float bmsVoltage = -1;
    auto stats = Battery.getStats();
    if (config.Battery.Enabled
            && stats->isVoltageValid()
            && stats->getVoltageAgeSeconds() < 60) {
        res = bmsVoltage = stats->getVoltage();
    }

    if (log) {
        DTU_LOGD("BMS: %.2f V, MPPT: %.2f V, inverter %s: %.2f",
                bmsVoltage, chargeControllerVoltage, inverter.second, inverter.first);
    }

    return res;
}

/**
 * calculate the AC output power (limit) to set, such that the inverter uses
 * the given power on its DC side, i.e., adjust the power for the inverter's
 * efficiency.
 */
uint16_t PowerLimiterClass::dcPowerBusToInverterAc(uint16_t dcPower) const
{
    // account for losses between power bus and inverter (cables, junctions...)
    auto const& config = Configuration.get();
    float lossesFactor = 1.00 - static_cast<float>(config.PowerLimiter.ConductionLosses)/100;

    // we cannot know the efficiency at the new limit. even if we could we
    // cannot know which inverter is assigned which limit. hence we use a
    // reasonable, conservative, fixed inverter efficiency.
    return 0.95 * lossesFactor * dcPower;
}

/**
 * implements the "uncoditional full solar passthrough" mode of operation. in this mode of
 * operation, the inverters shall behave as if they were connected to the solar
 * panels directly, i.e., all solar power (and only solar power) is converted
 * to AC power, independent from the power meter reading.
 */
void PowerLimiterClass::unconditionalFullSolarPassthrough()
{
    auto now = millis();
    if ((now - _lastCalculation) < _calculationBackoffMs) { return; }
    _lastCalculation = now;

    for (auto const& upInv : _inverters) {
        if (!upInv->isEligible()) { continue; }
        if (!upInv->isBatteryPowered()) { upInv->setMaxOutput(); }
    }

    uint16_t targetOutput = 0;

    auto solarChargerOutput = SolarCharger.getStats()->getOutputPowerWatts();
    if (solarChargerOutput) {
        targetOutput = static_cast<uint16_t>(std::max<int32_t>(0, *solarChargerOutput));
        targetOutput = dcPowerBusToInverterAc(targetOutput);
    }

    _calculationBackoffMs = 1 * 1000;
    updateInverterLimits(targetOutput, sBatteryPoweredFilter, sBatteryPoweredExpression);
    return announceStatus(Status::UnconditionalSolarPassthrough);
}

uint8_t PowerLimiterClass::getInverterUpdateTimeouts() const
{
    uint8_t res = 0;
    for (auto const& upInv : _inverters) {
        res += upInv->getUpdateTimeouts();
    }
    return res;
}

uint8_t PowerLimiterClass::getPowerLimiterState() const
{
    bool reachable = false;
    bool producing = false;
    for (auto const& upInv : _inverters) {
        reachable |= upInv->isReachable();
        producing |= upInv->isProducing();
    }

    if (!reachable) {
        return PL_UI_STATE_INACTIVE;
    }

    if (!producing) {
        return PL_UI_STATE_CHARGING;
    }

    return ((_batteryState == BatteryState::DISCHARGE_ALLOWED || _batteryState == BatteryState::DISCHARGE_NIGHT))
        ? PL_UI_STATE_USE_SOLAR_AND_BATTERY : PL_UI_STATE_USE_SOLAR_ONLY;
}

uint16_t PowerLimiterClass::calcTargetOutput(bool loggingRequested) const
{
    auto const& config = Configuration.get();
    auto targetConsumption = config.PowerLimiter.TargetPowerConsumption;
    auto baseLoad = config.PowerLimiter.BaseLoadLimit;

    auto meterValid = PowerMeter.isDataValid();
    auto meterValue = PowerMeter.getPowerTotal();

    if (loggingRequested) {
        DTU_LOGD("targeting %d W, base load is %u W, power meter reads %.1f W (%s)",
                targetConsumption, baseLoad, meterValue,
                (meterValid?"valid":"stale"));
    }

    if (!meterValid) { return baseLoad; }

    // the desired total output of all eligible inverters is whatever they are
    // producing right now plus the difference between the target consumption
    // and the power meter reading
    auto roundedMeterValue = static_cast<int16_t>(meterValue + (meterValue > 0 ? 0.5 : -0.5));

    // we have to correct the meter reading if there are inverters connected to
    // AC between the grid (billing meter) and OpenDTU-OnBattery's power meter.
    // example: billing meter in the basement, inverter connected next to it,
    // and an additional power meter in the flat which is read by OpenDTU-
    // OnBattery. in that case power produced by the respective inverter is
    // still registered as consumed power by the power meter as it flows into
    // the household, even though it is not billed. essentially, we derive the
    // billing meter's reading, whose value we actually want to optimize to
    // reach the target consumption setting value.
    for (auto const& upInv : _inverters) {
        if (upInv->isBehindPowerMeter()) { continue; }

        // it is to be expected that solar-powered inverters are unreachable
        // during the night, in which case we don't want to account for their
        // last reported AC output, as they are not producing power.
        auto isDayPeriod = SunPosition.isDayPeriod();
        if (upInv->isSolarPowered() && !upInv->isReachable() && !isDayPeriod) { continue; }

        // in all other cases, even for unreachable inverters, we assume that
        // they still produce the amount of AC output that they last reported.
        // if we assumed unreachable inverters are not producing, we will
        // potentially produce way too much power. as information is missing
        // that could make sure we do the right thing, we have to make an
        // assumption about unreachable inverters.
        roundedMeterValue -= upInv->getCurrentOutputAcWatts();
    }

    int16_t currentTotalOutput = 0;
    for (auto const& upInv : _inverters) {
        // non-eligible inverters don't participate in this DPL round at all.
        // inverters in standby report 0 W output, so we can iterate them.
        if (!upInv->isEligible()) { continue; }

        currentTotalOutput += upInv->getCurrentOutputAcWatts();
    }

    // this value is negative if we are exporting more than "targetConsumption"
    // power to the grid using generators other than DPL-governed inverters.
    int16_t targetOutput = currentTotalOutput + roundedMeterValue - targetConsumption;

    // if we are already exporting more power than the (negative) target
    // consumption value allows us to, we don't want DPL-governed inverters to
    // produce any power at all.
    if (targetOutput < 0) { return 0; }

    return static_cast<uint16_t>(targetOutput);
}

/**
 * assigns new limits to all inverters matching the filter. returns the total
 * amount of power these inverters are expected to produce after the new limits
 * were applied.
 */
uint16_t PowerLimiterClass::updateInverterLimits(uint16_t powerRequested,
        PowerLimiterClass::inverter_filter_t filter, std::string const& filterExpression)
{
    std::vector<PowerLimiterInverter*> matchingInverters;
    uint16_t producing = 0; // sum of AC power the matching inverters produce now

    for (auto& upInv : _inverters) {
        if (!filter(*upInv)) { continue; }

        if (!upInv->isEligible()) { continue; }

        producing += upInv->getCurrentOutputAcWatts();
        matchingInverters.push_back(upInv.get());
    }

    if (matchingInverters.empty()) { return 0; }

    // if we update battery-powered inverters and the battery is in the STOP state,
    // we must put all battery-powered inverters into standby mode,
    // regardless of whether the standby option is enabled or not.
    if ((matchingInverters[0]->isBatteryPowered()) && (_batteryState == BatteryState::STOP)) {
        for (auto pInv : matchingInverters) { pInv->standby(); }
        DTU_LOGD("battery is in STOP state, all battery-powered inverters are put into standby.");
        return 0;
    }

    int32_t diff = powerRequested - producing;

    auto const& config = Configuration.get();

    uint16_t hysteresis = config.PowerLimiter.TargetPowerConsumptionHysteresis;
    if (matchingInverters[0]->isBatteryPowered()) {

        // special handling for battery-powered inverters
        auto oGuardHysteresis = BatteryGuard.getHysteresis();
        if (oGuardHysteresis.has_value()) { hysteresis = oGuardHysteresis.value(); } // high priority
    }

    bool plural = matchingInverters.size() != 1;
    DTU_LOGD("requesting %d W from %d %s inverter%s currently "
            "producing %d W (diff %i W, hysteresis %d W)",
            powerRequested, matchingInverters.size(), filterExpression.c_str(),
            (plural?"s":""), producing, diff, hysteresis);

    // if 0 W are requested, we set hysteresis to 0 to basically ignore it
    // which allows battery-powered inverters to go into standby and avoid
    // that the battery gets fully discharged.
    if (powerRequested == 0) {
        hysteresis = 0;
    }

    if (std::abs(diff) < static_cast<int32_t>(hysteresis)) { return producing; }

    uint16_t covered = 0;

    if (diff < 0) {
        uint16_t reduction = static_cast<uint16_t>(diff * -1);

        uint16_t totalMaxReduction = 0;
        for (auto const pInv : matchingInverters) {
            totalMaxReduction += pInv->getMaxReductionWatts(false/*no standby*/);
        }

        // test whether we need to put at least one of the inverters into
        // standby to achieve the requested reduction.
        bool allowStandby = (totalMaxReduction < reduction);

        std::sort(matchingInverters.begin(), matchingInverters.end(),
                [allowStandby](auto const a, auto const b) {
                    auto aReduction = a->getMaxReductionWatts(allowStandby);
                    auto bReduction = b->getMaxReductionWatts(allowStandby);
                    return aReduction > bReduction;
                });

        for (auto pInv : matchingInverters) {
            auto maxReduction = pInv->getMaxReductionWatts(allowStandby);
            if (reduction > 0 && maxReduction > 0
                    && reduction >= hysteresis && maxReduction >= hysteresis) {
                reduction -= pInv->applyReduction(reduction, allowStandby);
            }
            covered += pInv->getExpectedOutputAcWatts();
        }
    }
    else {
        uint16_t increase = static_cast<uint16_t>(diff);

        std::sort(matchingInverters.begin(), matchingInverters.end(),
                [](auto const a, auto const b) {
                    return a->getMaxIncreaseWatts() > b->getMaxIncreaseWatts();
                });

        for (auto pInv : matchingInverters) {
            auto maxIncrease = pInv->getMaxIncreaseWatts();
            if (increase > 0 && maxIncrease > 0
                    && increase >= hysteresis && maxIncrease >= hysteresis) {
                increase -= pInv->applyIncrease(increase);
            }
            covered += pInv->getExpectedOutputAcWatts();
        }
    }

    DTU_LOGD("will cover %d W using %d %s inverter%s",
            covered, matchingInverters.size(),
            filterExpression.c_str(), (plural?"s":""));

    return covered;
}

// calculates how much power the battery-powered inverters shall draw from the
// power bus, which we call the part of the circuitry that is supplied by the
// solar charge controller(s), possibly an AC charger, as well as the battery.
uint16_t PowerLimiterClass::calcPowerBusUsage(uint16_t powerRequested) const
{
    // We check if the PSU is on and disable battery-powered inverters in this
    // case. The PSU should reduce power or shut down first before the
    // battery-powered inverters kick in. The only case where this is not
    // desired is if the battery is over the Full Solar Passthrough Threshold.
    // In this case battery-powered inverters should produce power and the PSU
    // will shut down as a consequence.
    if (!isFullSolarPassthroughActive() && GridCharger.getAutoPowerStatus()) {
        DTU_LOGD("DC power bus usage blocked by GridCharger auto power");
        return 0;
    }

    if (Battery.getStats()->getImmediateChargingRequest()) {
        DTU_LOGD("DC power bus usage blocked by immediate charging request");
        return 0;
    }

    if (_batteryState == BatteryState::STOP) {
        DTU_LOGD("DC power bus usage blocked by battery below the stop threshold");
        return 0;
    }

    uint16_t solarOutputDc = 0;
    uint16_t solarOutputAc = 0;

    if (Surplus.isSurplusEnabled()) {
        if (isFullSolarPassthroughActive()) {
            // we use the solar-surplus power to determine how much power
            // the battery-powered inverters shall draw from the DC power bus.

            // we need the latest stats of the battery-powered inverters
            uint32_t latestBatteryInverterStats = 0;
            bool batteryInverterStatsAvailable = false;
            for (auto const& upInv : _inverters) {
                if (!upInv->isEligible()) { continue; }
                if (!upInv->isBatteryPowered()) { continue; }
                auto oStatsMillis = upInv->getLatestStatsMillis();
                if (oStatsMillis.has_value()) {
                    latestBatteryInverterStats = std::max(*oStatsMillis, latestBatteryInverterStats);
                    batteryInverterStatsAvailable = true;
                }
            }

            if (!batteryInverterStatsAvailable) {
                DTU_LOGE("cannot calculate solar-surplus power as no stats are available for battery-powered inverters");
            } else {
                solarOutputAc = Surplus.calculateSurplus(powerRequested, getBatteryInvertersOutputAcWatts(), latestBatteryInverterStats);
                solarOutputDc = solarOutputAc / 0.95f; // convert AC to DC power, conduction losses can be ignored here
                if (solarOutputAc > powerRequested) {
                    DTU_LOGD("using %u/%u W DC/AC from DC power bus (solar-surplus)", solarOutputDc, solarOutputAc);
                    return solarOutputAc;
                }
            }
        } else {
            // in case of stop threshold reached, we switch to idle and cleanup the state machine
            Surplus.stopSurplus();
        }
    }

    // solar-passthrough can not be used if surplus is active
    if (!Surplus.isSurplusActive()) {
        solarOutputDc = getSolarPassthroughPower();
        solarOutputAc = dcPowerBusToInverterAc(solarOutputDc);

        // full-solar-passthrough can not be used if surplus is enabled
        if (isFullSolarPassthroughActive() && solarOutputAc > powerRequested && !Surplus.isSurplusEnabled()) {
            DTU_LOGD("using %u/%u W DC/AC from DC power bus (full solar-passthrough)",
                    solarOutputDc, solarOutputAc);

            return solarOutputAc;
        }
    }

    auto oBatteryDischargeLimit = getBatteryDischargeLimit();
    if (!oBatteryDischargeLimit) {
        DTU_LOGD("granting %d W from DC power bus (no battery discharge "
                "limit), solar power is %u/%u W DC/AC",
                powerRequested, solarOutputDc, solarOutputAc);
        return powerRequested;
    }

    auto batteryAllowanceAc = dcPowerBusToInverterAc(*oBatteryDischargeLimit);

    DTU_LOGD("battery allowance is %u/%u W DC/AC, solar power is %u/%u W DC/AC, "
            "requested are %u W AC",
            *oBatteryDischargeLimit, batteryAllowanceAc,
            solarOutputDc, solarOutputAc, powerRequested);

    uint16_t allowance = batteryAllowanceAc + solarOutputAc;
    return std::min(powerRequested, allowance);
}

bool PowerLimiterClass::updateInverters()
{
    bool busy = false;

    for (auto& upInv : _inverters) {
        if (upInv->update()) { busy = true; }
    }

    auto iter = _retirees.begin();
    while (iter != _retirees.end()) {
        if ((*iter)->retire()) {
            busy = true;
            ++iter;
            continue;
        }

        iter = _retirees.erase(iter);
    }

    return busy;
}

uint16_t PowerLimiterClass::getSolarPassthroughPower() const
{
    if (!isSolarPassThroughEnabled() || isBelowStopThreshold()) {
        return 0;
    }

    std::optional<float> oSolarChargerOutput = SolarCharger.getStats()->getOutputPowerWatts();

    // This value can be negative if a charge controller with a load output is used
    // and the load is consuming more power than the charge controller is producing.
    return std::max<float>(0, oSolarChargerOutput.value_or(0));
}

float PowerLimiterClass::getBatteryInvertersOutputAcWatts() const
{
    float res = 0;

    for (auto const& upInv : _inverters) {
        if (!upInv->isBatteryPowered()) { continue; }
        // TODO(schlimmchen): we must use the DC power instead, as the battery
        // voltage drops proportional to the DC current draw, but the AC power
        // output does not correlate with the battery current or voltage.
        res += upInv->getCurrentOutputAcWatts();
    }

    return res;
}

std::optional<uint16_t> PowerLimiterClass::getBatteryDischargeLimit() const
{
    if ((_batteryState == BatteryState::STOP) || (_batteryState == BatteryState::NO_DISCHARGE)) { return 0; }

    auto currentLimit = Battery.getDischargeCurrentLimit();
    if (currentLimit == FLT_MAX) { return std::nullopt; }

    if (currentLimit <= 0) { currentLimit = -currentLimit; }

    // this uses inverter voltage since there is a voltage drop between
    // battery and inverter, so since we are regulating the inverter
    // power we should use its voltage.
    auto inverter = getInverterDcVoltage();
    if (inverter.first <= 0) {
        DTU_LOGE("could not determine inverter voltage");
        return 0;
    }

    return inverter.first * currentLimit;
}

bool PowerLimiterClass::testThreshold(float socThreshold, float voltThreshold,
        std::function<bool(float, float)> compare) const
{
    auto const& config = Configuration.get();

    // prefer SoC provided through battery interface, unless disabled by user
    auto stats = Battery.getStats();
    if (!config.PowerLimiter.IgnoreSoc
            && config.Battery.Enabled
            && socThreshold > 0.0
            && stats->isSoCValid()
            && stats->getSoCAgeSeconds() < 60) {
              return compare(stats->getSoC(), socThreshold);
    }

    // use voltage threshold as fallback
    if (voltThreshold <= 0.0) { return false; }

    return compare(_loadCorrectedVoltage, voltThreshold);
}

bool PowerLimiterClass::isStartThresholdReached() const
{
    return testThreshold(
            getPrioritySoCStartThreshold(),
            getPriorityVoltageStartThreshold(),
            [](float a, float b) -> bool { return a >= b; }
    );
}

bool PowerLimiterClass::isStopThresholdReached() const
{
    return testThreshold(
            getPrioritySoCStopThreshold(),
            getPriorityVoltageStopThreshold(),
            [](float a, float b) -> bool { return a <= b; }
    );
}

bool PowerLimiterClass::isBelowStopThreshold() const
{
    return testThreshold(
            getPrioritySoCStopThreshold(),
            getPriorityVoltageStopThreshold(),
            [](float a, float b) -> bool { return a < b; }
    );
}

void PowerLimiterClass::calcNextInverterRestart()
{
    if (!usesBatteryPoweredInverter() && !usesSmartBufferPoweredInverter()) {
        _nextInverterRestart = { false, 0 };
        DTU_LOGD("automatic inverter restart disabled");
        return;
    }

    auto const& config = Configuration.get();
    struct tm timeinfo;
    getLocalTime(&timeinfo, 5); // always succeeds as we call this method only
                                // from the DPL loop *after* we already made
                                // sure that time information is available.

    // calculation first step is offset to next restart in minutes
    uint16_t dayMinutes = timeinfo.tm_hour * 60 + timeinfo.tm_min;
    uint16_t targetMinutes = config.PowerLimiter.RestartHour * 60;
    uint32_t restartMillis = 0;
    if (config.PowerLimiter.RestartHour > timeinfo.tm_hour) {
        // next restart is on the same day
        restartMillis = targetMinutes - dayMinutes;
    } else {
        // next restart is on next day
        restartMillis = 1440 - dayMinutes + targetMinutes;
    }

    DTU_LOGD("Localtime read %02d:%02d / configured RestartHour %d",
            timeinfo.tm_hour, timeinfo.tm_min, config.PowerLimiter.RestartHour);
    DTU_LOGD("dayMinutes %d / targetMinutes %d", dayMinutes, targetMinutes);
    DTU_LOGD("next inverter restart in %d minutes", restartMillis);

    // convert unit for next restart to milliseconds and add current uptime
    restartMillis *= 60000;
    restartMillis += millis();

    DTU_LOGI("next inverter restart @ %d millis", restartMillis);

    _nextInverterRestart = { true, restartMillis };
}

bool PowerLimiterClass::isSolarPassThroughEnabled() const
{
    auto const& config = Configuration.get();

    // solar passthrough only applies to setups with battery-powered inverters
    if (!usesBatteryPoweredInverter()) { return false; }

    // solarcharger is needed for solar passthrough
    if (!config.SolarCharger.Enabled) { return false; }

    return config.PowerLimiter.SolarPassThroughEnabled;
}

bool PowerLimiterClass::usesBatteryPoweredInverter() const
{
    for (auto const& upInv : _inverters) {
        if (upInv->isBatteryPowered()) { return true; }
    }

    return false;
}

bool PowerLimiterClass::usesSmartBufferPoweredInverter() const
{
    for (auto const& upInv : _inverters) {
        if (upInv->isSmartBufferPowered()) { return true; }
    }

    return false;
}

bool PowerLimiterClass::isGovernedBatteryPoweredInverterProducing() const
{
    for (auto const& upInv : _inverters) {
        if (upInv->isBatteryPowered() && upInv->isProducing()) { return true; }
    }
    return false;
}

float PowerLimiterClass::getPrioritySoCStartThreshold(void) const
{
    return BatteryGuard.getSoCStartThreshold().value_or(Configuration.get().PowerLimiter.BatterySocStartThreshold);
}

float PowerLimiterClass::getPrioritySoCStopThreshold(void) const
{
    return BatteryGuard.getSoCStopThreshold().value_or(Configuration.get().PowerLimiter.BatterySocStopThreshold);
}

float PowerLimiterClass::getPriorityVoltageStartThreshold(void) const
{
    return BatteryGuard.getVoltageStartThreshold().value_or(Configuration.get().PowerLimiter.VoltageStartThreshold);
}

float PowerLimiterClass::getPriorityVoltageStopThreshold(void) const
{
    return BatteryGuard.getVoltageStopThreshold().value_or(Configuration.get().PowerLimiter.VoltageStopThreshold);
}

bool PowerLimiterClass::areDevicesReadyAfterStartup() {
    auto ready = true;

    // fast return if we already know the devices are ready after startup
    if (_devicesReadyAfterStartup) { return true; }

    // the battery state is only evaluated if we govern a battery powered inverter
    if (ready && usesBatteryPoweredInverter()) {

        // the battery thresholds use the SoC if the battery interface is enabled and the SoC is not ignored
        // (see canUseSoCThresholds in the web UI), otherwise a voltage. Without a source the voltage is 0 V,
        // which counts as 'stop threshold reached' and would discard the restored battery state.
        auto const& config = Configuration.get();
        bool socMode = config.Battery.Enabled && !config.PowerLimiter.IgnoreSoc;
        ready = socMode ? Battery.getStats()->isSoCValid() : (getBatteryVoltage() > 0);
    }

    // the 'recharge helper' is only evaluated if he is in the start state
    if (ready && BatteryGuard.isRechargeHelperInStateStart()) {

        // if the 'recharge helper' is in start state (system startup or configuration update)
        // we have to calculate the thresholds before we use them in the DPL loop.
        ready = BatteryGuard.calculateRechargeHelper();
    }

    // add additional devices here if needed, for example Solar-Charger or AC-Charger?

    if (!ready) {

        // we do not wait infinitely, the 15-second timeout starts when we wait for the first time
        if (_devicesPendingSince == 0) { _devicesPendingSince = millis(); }
        if ((millis() - _devicesPendingSince) < 15 * 1000) { return false; }
    }

    // if we reach this point, all required devices are ready after startup or they have passed their
    // respective timeouts and we proceed with fallback values if necessary
    _devicesReadyAfterStartup = true;
    return true;
}

void PowerLimiterClass::serializeRT(JsonObject root) const
{
    // Skip serialization if we do not govern a battery powered inverter
    if (!usesBatteryPoweredInverter()) { return; }

    // Note: Up to now the PowerLimiterClass does not use a mutex
    // As long as we read and write during startup or from the main task, we are fine.
    JsonObject obj = root[getIdRT()].to<JsonObject>();
    obj[FROM_START] = _fromStart;
    obj[ONE_STOP_PER_NIGHT_DONE] = _oneStopPerNightDone;
}

void PowerLimiterClass::deserializeRT(JsonObject obj)
{
    // Note: Up to now the PowerLimiterClass does not use a mutex
    // As long as we read and write during startup or from the main task, we are fine.
    // We can not use the write epoch time to determine whether the serialized data is outdated,
    // because the system time may not be available at the time of deserialization
    // we do this check later when the system time is available
    uint8_t dataValidCounter = 0;
    auto fromStart = false;
    auto oneStopPerNightDone = false;

    time_t batteryStateSaveEpoch = Runtime.getWriteEpochTime();
    if (batteryStateSaveEpoch != 0) {
        ++dataValidCounter;
    }
    if (obj[FROM_START].is<bool>()) {
        fromStart = obj[FROM_START];
        ++dataValidCounter;
    }
    if (obj[ONE_STOP_PER_NIGHT_DONE].is<bool>()) {
        oneStopPerNightDone = obj[ONE_STOP_PER_NIGHT_DONE];
        ++dataValidCounter;
    }

    // Only apply the deserialized values if all fields are valid
    if (dataValidCounter != 3) { return; }

    // The battery state is a snapshot that becomes outdated within minutes. It is only valid
    // after a planned restart (software reset), because the RestartHelper writes the runtime
    // data right before it. After a crash, watchdog, brownout or power cycle the file was written
    // at some earlier point in time, so we keep the default state.
    if (esp_reset_reason() != ESP_RST_SW) {
        DTU_LOGI("no planned restart, battery state not restored");
        return;
    }

    _batteryStateSaveEpoch = batteryStateSaveEpoch;
    _fromStart = fromStart;
    _oneStopPerNightDone = oneStopPerNightDone;
    DTU_LOGI("battery state restored (from start: %d, one stop per night done: %d)",
            _fromStart, _oneStopPerNightDone);
}

/*
 * returns true if the consumption power has changed more as the double hysteresis since the last check
 * Note: we do not handle all cases. For example if all inverters are in standby and will be switched on!
 */
bool PowerLimiterClass::isConsumptionPowerChangeSufficient() {

    // if power meter data is not valid, we abort
    if (!PowerMeter.isDataValid()) { return false; }

    // if the power meter data has not changed since the last check, we abort
    auto newPowerMeterUpdate = PowerMeter.getLastUpdate();
    if (newPowerMeterUpdate == _lastPowerMeterUpdate) { return false; }

    // we got new power meter data, we can do a fast pre check if the consumption power change is sufficient
    auto newConsumptionPower = calcTargetOutput(false);
    auto totalUpperPower = Configuration.get().PowerLimiter.TotalUpperPowerLimit;
    uint16_t hysteresis = Configuration.get().PowerLimiter.TargetPowerConsumptionHysteresis * 2; // double the hysteresis

    // we calculate the upper power limit of all active inverters and the lower power limit if only one inverter is producing.
    uint16_t lowerPowerOneActiveInverter = totalUpperPower;
    uint16_t upperPowerAllActiveInverter = 0;
    bool hasActiveInverter = false;
    for (auto const& upInv : _inverters) {
        if (!upInv->isEligible()) { continue; }
        if (!upInv->isProducing()) { continue; }

        hasActiveInverter = true;
        if (upInv->getLowerPowerLimit() < lowerPowerOneActiveInverter) { lowerPowerOneActiveInverter = upInv->getLowerPowerLimit(); }
        upperPowerAllActiveInverter += upInv->getUpperPowerLimit();
    }
    upperPowerAllActiveInverter = std::min(upperPowerAllActiveInverter, totalUpperPower);

    // if we don't have any active inverter, we abort
    if (!hasActiveInverter) { return false; }

    // the power change is sufficient if we are at least with one value inside the lower and upper power limits
    // and the change is bigger than the double of the hysteresis.
    auto result = true;
    if (((_lastConsumptionPower > upperPowerAllActiveInverter) && (newConsumptionPower > upperPowerAllActiveInverter))
        || ((_lastConsumptionPower < lowerPowerOneActiveInverter) && (newConsumptionPower < lowerPowerOneActiveInverter))
        || ((std::abs(newConsumptionPower - _lastConsumptionPower) < hysteresis))) {
        result = false;
    }

    // todo: remove information log after testing
    static uint32_t lastLogTime = 0;
    static uint32_t saveTimeTotal = 0;
    static float exportEnergy = 0.0f;
    static float importEnergy = 0.0f;
    if (result && (_lastCalculation > 0)) {
        if ((millis() - _lastCalculation) < _calculationBackoffMs) {
            auto saveTime = _calculationBackoffMs - millis() + _lastCalculation;
            saveTimeTotal += saveTime;
            auto newPower = (newConsumptionPower > upperPowerAllActiveInverter) ? upperPowerAllActiveInverter : newConsumptionPower;
            auto oldPower = (_lastConsumptionPower > upperPowerAllActiveInverter) ? upperPowerAllActiveInverter : _lastConsumptionPower;
            float diffPower = newPower - oldPower;
            if (diffPower >= 0.0f) {
                importEnergy += diffPower * (saveTime / 1000.0f);   // in watt-seconds
            } else {
                exportEnergy += -diffPower * (saveTime / 1000.0f);  // in watt-seconds
            }
        }
    }
    if (millis() - lastLogTime > 30*1000) {
        DTU_LOGI("Stable-Time: save time total: %us, less export energy: %.3fWh, less import energy: %.3fWh",
            saveTimeTotal / 1000, exportEnergy / (60.0f * 60.0f), importEnergy / (60.0f * 60.0f));
        DTU_LOGI("Stable-Time: power range: %uW - %uW, minimum power change: %uW",
            lowerPowerOneActiveInverter, upperPowerAllActiveInverter, hysteresis);
        lastLogTime = millis();
    }
    // todo: remove information log after testing

    _lastPowerMeterUpdate = newPowerMeterUpdate;
    _lastConsumptionPower = newConsumptionPower;
    return result;
}

/*
 * initialization of the instances of all ATF-configured inverters
 * initialization requires a power limiter inverter instance and either cached ATF data
 * or the maximum inverter power
 */
bool PowerLimiterClass::initATFAll(void) {

    // count the number of currently active ATF inverters
    uint16_t activeCount = 0;
    for (auto const& upInv : _inverters) {
        if (upInv->isATFActive()) { ++activeCount; }
    }

    bool allDone = true;
    for (auto const& upInv : _inverters) {
        if (!upInv->isBatteryPowered() || !upInv->isATFEnabled() || upInv->isATFActive()) { continue; }

        // check if we have reached the maximum number of active ATF inverters
        if (activeCount >= upInv->getATFMaxSupportedInverter()) {
            DTU_LOGW("Maximum of %u active ATF inverters reached, skipping additional ATF inverters",
                static_cast<unsigned>(upInv->getATFMaxSupportedInverter()));
            break;
        }

        // The cache can initialize ATF even if the inverter's maximum power is not yet known.
        auto maxPower = upInv->getInverterMaxPowerWatts();
        if (!upInv->initATF(maxPower, upInv->getSerial())) {
            allDone = false;
            continue;
        }
        ++activeCount;
    }

    if (allDone) {
        // all inverters have been processed, now we can free any unused ATF cache if necessary
        auto iter = _inverters.begin();
        if (iter != _inverters.end()) { (*iter)->freeATFCache(0); }
    }
    return allDone;
}

/*
 * handle the ATF cache for all inverters
 */
void PowerLimiterClass::handleATFCache(void) {
    auto const& config = Configuration.get();

    auto canUseATF = [&config](uint64_t serial) -> bool {
        for (size_t i = 0; i < INV_MAX_COUNT; ++i) {
            auto const& inv = config.PowerLimiter.Inverters[i];
            if (inv.Serial == 0ULL) { break; }
            if (inv.Serial == serial) {
                return inv.IsGoverned
                        && inv.PowerSource == PowerLimiterInverterConfig::InverterPowerSource::Battery
                        && inv.UseATF;
            }
        }
        return false;
    };

    // remove obsolete cache entries even when their inverters no longer have an instance
    // this can happen after disabling the DPL feature or removing inverters from the configuration
    for (auto serial : InverterATF::getATFCacheSerials()) {
        if (serial != 0 && !canUseATF(serial)) { InverterATF::freeATFCache(serial); }
    }

    // move the ATF data to the temporary cache for inverters that are still used and active
    // the temporary cache will be used later if the inverter is re-initialized
    for (auto const& upInv : _inverters) {
        if (canUseATF(upInv->getSerial()) && upInv->isATFActive()) { upInv->moveATFDataToCache(); }
    }
}

/*
 * update the ATF data of all ATF configured inverters
 * this function should be called periodically to keep the ATF data up-to-date
 */
void PowerLimiterClass::updateATFAllData(void) {

    // check if it is time to print the ATF report
    bool doReport = false;
    if (millis() - _lastATFReport > 60 * 1000) {
        doReport = true;
        _lastATFReport = millis();
    }

    // update the ATF data with the current power and limit
    for (auto& upInv : _inverters) {
        if (upInv->isATFActive() && upInv->isEligible() && upInv->isReachable()
                && upInv->isProducing() && !upInv->hasPendingCommands()) {
            upInv->updateATFData();
        }
        if (doReport) { upInv->printATFReport(); }
    }
}

/*
 * get the ATF power for a specific inverter
 * used to show the ATF calculated power at the web-UI
 */
std::optional<uint16_t> PowerLimiterClass::getATFInverterPower(uint64_t inverterSerial, float limit) const {

    // lock the inverters deque to safely access the inverters
    // because the web-UI may access the inverters deque, we use a mutex to protect it
    std::lock_guard<std::mutex> lock(_dplMutex);

    for (auto& upInv : _inverters) {
        if (!upInv->isATFActive()) { continue; }
        if (upInv->getSerial() != inverterSerial) { continue; }

        // found matching inverter, get power for the given limit
        return upInv->getATFPower(limit);
    }
    return std::nullopt;
}
