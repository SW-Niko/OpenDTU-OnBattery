<template>
    <BasePage :title="$t('batteryguardadmin.BatteryGuardSettings')" :isLoading="dataLoading">
        <BootstrapAlert v-model="showAlert" dismissible :variant="alertType">
            {{ alertMessage }}
        </BootstrapAlert>

        <BootstrapAlert v-model="configAlert" variant="warning">
            {{ $t('batteryguardadmin.ConfigAlertMessage') }}
        </BootstrapAlert>

        <CardElement
            :text="$t('batteryguardadmin.ConfigHints')"
            textVariant="text-bg-primary"
            v-if="getConfigHints().length"
        >
            <div class="row">
                <div class="col-sm-12">
                    {{ $t('batteryguardadmin.ConfigHintsIntro') }}
                    <ul class="mb-0">
                        <li v-for="(hint, idx) in getConfigHints()" :key="idx">
                            <b v-if="hint.severity === 'requirement'"
                                >{{ $t('batteryguardadmin.ConfigHintRequirement') }}:</b
                            >
                            <b v-if="hint.severity === 'optional'">{{ $t('batteryguardadmin.ConfigHintOptional') }}:</b>
                            {{ $t('batteryguardadmin.ConfigHint' + hint.subject) }}
                        </li>
                    </ul>
                </div>
            </div>
        </CardElement>

        <form @submit="saveConfig" v-if="!configAlert">
            <CardElement :text="$t('batteryguardadmin.BatteryGuardConfiguration')" textVariant="text-bg-primary">
                <InputElement
                    :label="$t('batteryguardadmin.EnableBatteryGuard')"
                    v-model="batteryGuardConfig.enabled"
                    type="checkbox"
                    wide
                />

                <div
                    v-if="!batteryGuardConfig.enabled"
                    class="alert alert-secondary"
                    role="alert"
                    v-html="$t('batteryguardadmin.UseInfo')"
                ></div>
            </CardElement>

            <template v-if="batteryGuardConfig.enabled">
                <CardElement
                    :text="$t('batteryguardadmin.BatteryGuardLimiter')"
                    textVariant="text-bg-primary"
                    add-space
                >
                    <InputElement
                        v-on:change="checkOptionLimiter"
                        :label="$t('batteryguardadmin.CompensationEnabled')"
                        v-model="batteryGuardConfig.voltage_drop_compensation_enabled"
                        type="checkbox"
                        wide
                    />

                    <template v-if="batteryGuardConfig.voltage_drop_compensation_enabled">
                        <InputElement
                            :label="$t('batteryguardadmin.LowVoltageLimiterEnabled')"
                            v-model="batteryGuardConfig.low_voltage_limiter_enabled"
                            type="checkbox"
                            :tooltip="$t('batteryguardadmin.LowVoltageLimiterHint')"
                            wide
                            :disabled="
                                batteryGuardConfig.recharge_helper_enabled &&
                                batteryGuardConfig.duration_stage1 > 0 &&
                                !batteryGuardConfig.use_voltage_thresholds
                            "
                        />

                        <template v-if="batteryGuardConfig.low_voltage_limiter_enabled">
                            <InputElement
                                :label="$t('batteryguardadmin.DPLStopThreshold')"
                                v-model="batteryGuardConfig.dpl_stop_threshold"
                                type="number"
                                min="0"
                                max="100"
                                step="1"
                                postfix="V"
                                :tooltip="$t('batteryguardadmin.DPLStopThresholdHint')"
                                wide
                                :disabled="true"
                            />
                        </template>

                        <InputElement
                            :label="$t('batteryguardadmin.InternalResistance')"
                            v-model="batteryGuardConfig.internal_resistance"
                            type="number"
                            min="0"
                            max="50"
                            step="0.1"
                            postfix="mΩ"
                            :tooltip="$t('batteryguardadmin.InternalResistanceHint')"
                            wide
                        />
                    </template>

                    <div
                        v-if="!batteryGuardConfig.voltage_drop_compensation_enabled"
                        class="alert alert-secondary"
                        role="alert"
                        v-html="$t('batteryguardadmin.LimitInfo')"
                    ></div>
                </CardElement>
            </template>

            <template v-if="batteryGuardConfig.enabled">
                <CardElement
                    :text="$t('batteryguardadmin.RechargeConfiguration')"
                    textVariant="text-bg-primary"
                    add-space
                >
                    <InputElement
                        v-on:change="checkOptionThresholds"
                        :label="$t('batteryguardadmin.RechargeHelperEnabled')"
                        v-model="batteryGuardConfig.recharge_helper_enabled"
                        type="checkbox"
                        wide
                    />

                    <template v-if="batteryGuardConfig.recharge_helper_enabled">
                        <InputElement
                            :label="$t('batteryguardadmin.RechargeHelperExcessiveDisabled')"
                            v-model="batteryGuardConfig.excessive_solar_power_disabled"
                            type="checkbox"
                            :tooltip="$t('batteryguardadmin.RechargeHelperExcessiveHint')"
                            wide
                        />

                        <hr />

                        <h5 class="row fs-6">
                            <span class="col-sm-4 text-sm-end">
                                {{ $t('batteryguardadmin.RechargeSection', { number: 1 }) }}
                                <BIconInfoCircle v-tooltip :title="$t('batteryguardadmin.RechargeStage1Hint')" />
                            </span>
                            <span class="col-sm-8">{{ $t('batteryguardadmin.RechargeStage1') }}</span>
                        </h5>

                        <InputElement
                            id="batteryGuardDurationIdle"
                            :label="$t('batteryguardadmin.RechargeDuration')"
                            v-model="batteryGuardConfig.duration_idle"
                            type="number"
                            min="1"
                            max="60"
                            step="1"
                            :postfix="$t('batteryguardadmin.Days')"
                            wide
                        />

                        <hr />

                        <h5 class="row fs-6">
                            <span class="col-sm-4 text-sm-end">
                                {{ $t('batteryguardadmin.RechargeSection', { number: 2 }) }}
                                <BIconInfoCircle v-tooltip :title="$t('batteryguardadmin.RechargeStage2Hint')" />
                            </span>
                            <span class="col-sm-8">{{ $t('batteryguardadmin.RechargeStage2') }}</span>
                        </h5>

                        <InputElement
                            id="batteryGuardDurationStage1"
                            :label="$t('batteryguardadmin.RechargeDuration')"
                            :model-value="batteryGuardConfig.duration_stage1"
                            @update:model-value="updateDurationStage1"
                            type="number"
                            min="0"
                            max="30"
                            step="1"
                            :postfix="$t('batteryguardadmin.Days')"
                            :tooltip="$t('batteryguardadmin.RechargeDurationHint')"
                            wide
                        />

                        <template v-if="batteryGuardConfig.duration_stage1 > 0">
                            <InputElement
                                :label="$t('batteryguardadmin.RechargeHelperUseVoltage')"
                                v-model="batteryGuardConfig.use_voltage_thresholds"
                                type="checkbox"
                                :tooltip="$t('batteryguardadmin.RechargeHelperUseVoltageHint')"
                                wide
                                :disabled="
                                    batteryGuardConfig.voltage_drop_compensation_enabled &&
                                    batteryGuardConfig.low_voltage_limiter_enabled
                                "
                            />

                            <template v-if="batteryGuardConfig.use_voltage_thresholds">
                                <InputElement
                                    :label="$t('batteryguardadmin.RechargeDplStartThreshold')"
                                    :model-value="batteryGuardConfig.dpl_start_threshold"
                                    type="number"
                                    postfix="V"
                                    wide
                                    disabled
                                />

                                <InputElement
                                    :label="$t('batteryguardadmin.RechargeMaxStartThreshold')"
                                    v-model="batteryGuardConfig.max_start_threshold"
                                    :class="{
                                        'input-warning':
                                            isThresholdWarning(
                                                batteryGuardConfig.max_start_threshold,
                                                batteryGuardConfig.dpl_start_threshold
                                            ) ||
                                            isStopThresholdAboveStart(
                                                batteryGuardConfig.max_start_threshold,
                                                batteryGuardConfig.max_stop_threshold
                                            ),
                                    }"
                                    type="number"
                                    min="0"
                                    max="100"
                                    step="0.1"
                                    postfix="V"
                                    :tooltip="$t('batteryguardadmin.RechargeMaxStartHint')"
                                    wide
                                />

                                <InputElement
                                    :label="$t('batteryguardadmin.RechargeDplStopThreshold')"
                                    :model-value="batteryGuardConfig.dpl_stop_threshold"
                                    type="number"
                                    postfix="V"
                                    wide
                                    disabled
                                />

                                <InputElement
                                    :label="$t('batteryguardadmin.RechargeMaxStopThreshold')"
                                    v-model="batteryGuardConfig.max_stop_threshold"
                                    :class="{
                                        'input-warning':
                                            isThresholdWarning(
                                                batteryGuardConfig.max_stop_threshold,
                                                batteryGuardConfig.dpl_stop_threshold
                                            ) ||
                                            isStopThresholdAboveStart(
                                                batteryGuardConfig.max_start_threshold,
                                                batteryGuardConfig.max_stop_threshold
                                            ),
                                    }"
                                    type="number"
                                    min="0"
                                    max="100"
                                    step="0.1"
                                    postfix="V"
                                    :tooltip="$t('batteryguardadmin.RechargeMaxStopHint')"
                                    wide
                                />
                            </template>

                            <template v-else>
                                <InputElement
                                    :label="$t('batteryguardadmin.RechargeDplStartThreshold')"
                                    :model-value="batteryGuardMetaData.dpl_soc_start_threshold"
                                    type="number"
                                    postfix="%"
                                    wide
                                    disabled
                                />

                                <InputElement
                                    :label="$t('batteryguardadmin.RechargeMaxStartThreshold')"
                                    v-model="batteryGuardConfig.max_soc_start_threshold"
                                    :class="{
                                        'input-warning':
                                            isThresholdWarning(
                                                batteryGuardConfig.max_soc_start_threshold,
                                                batteryGuardMetaData.dpl_soc_start_threshold
                                            ) ||
                                            isStopThresholdAboveStart(
                                                batteryGuardConfig.max_soc_start_threshold,
                                                batteryGuardConfig.max_soc_stop_threshold
                                            ),
                                    }"
                                    type="number"
                                    min="0"
                                    max="100"
                                    step="1"
                                    postfix="%"
                                    :tooltip="$t('batteryguardadmin.RechargeMaxStartHint')"
                                    wide
                                />

                                <InputElement
                                    :label="$t('batteryguardadmin.RechargeDplStopThreshold')"
                                    :model-value="batteryGuardMetaData.dpl_soc_stop_threshold"
                                    type="number"
                                    postfix="%"
                                    wide
                                    disabled
                                />

                                <InputElement
                                    :label="$t('batteryguardadmin.RechargeMaxStopThreshold')"
                                    v-model="batteryGuardConfig.max_soc_stop_threshold"
                                    :class="{
                                        'input-warning':
                                            isThresholdWarning(
                                                batteryGuardConfig.max_soc_stop_threshold,
                                                batteryGuardMetaData.dpl_soc_stop_threshold
                                            ) ||
                                            isStopThresholdAboveStart(
                                                batteryGuardConfig.max_soc_start_threshold,
                                                batteryGuardConfig.max_soc_stop_threshold
                                            ),
                                    }"
                                    type="number"
                                    min="0"
                                    max="100"
                                    step="1"
                                    postfix="%"
                                    :tooltip="$t('batteryguardadmin.RechargeMaxStopHint')"
                                    wide
                                />
                            </template>
                        </template>

                        <hr />

                        <h5 class="row fs-6">
                            <span class="col-sm-4 text-sm-end">
                                {{ $t('batteryguardadmin.RechargeSection', { number: 3 }) }}
                                <BIconInfoCircle v-tooltip :title="$t('batteryguardadmin.RechargeStage3Hint')" />
                            </span>
                            <span class="col-sm-8">{{ $t('batteryguardadmin.RechargeStage3') }}</span>
                        </h5>

                        <InputElement
                            id="batteryGuardDurationStage2"
                            :label="$t('batteryguardadmin.RechargeDuration')"
                            v-model="batteryGuardConfig.duration_stage2"
                            type="number"
                            min="0"
                            max="30"
                            step="1"
                            :postfix="$t('batteryguardadmin.Days')"
                            :tooltip="$t('batteryguardadmin.RechargeDurationHint')"
                            wide
                        />

                        <template v-if="batteryGuardConfig.duration_stage2 > 0">
                            <InputElement
                                :label="$t('batteryguardadmin.RechargeDplPowerLimit')"
                                :model-value="batteryGuardMetaData.upper_power_limit_used"
                                type="number"
                                postfix="W"
                                wide
                                disabled
                            />

                            <InputElement
                                :label="$t('batteryguardadmin.RechargePowerLimit')"
                                v-model="batteryGuardConfig.upper_power_limit"
                                :class="{
                                    'input-warning':
                                        typeof batteryGuardConfig.upper_power_limit === 'number' &&
                                        batteryGuardConfig.upper_power_limit >=
                                            batteryGuardMetaData.upper_power_limit_used,
                                }"
                                type="number"
                                min="0"
                                max="2000"
                                step="1"
                                postfix="W"
                                :tooltip="$t('batteryguardadmin.RechargePowerLimitHint')"
                                wide
                            />
                        </template>

                        <hr />

                        <h5 class="row fs-6">
                            <span class="col-sm-4 text-sm-end">
                                {{ $t('batteryguardadmin.RechargeSection', { number: 4 }) }}
                                <BIconInfoCircle v-tooltip :title="$t('batteryguardadmin.RechargeStage4Hint')" />
                            </span>
                            <span class="col-sm-8">{{ $t('batteryguardadmin.RechargeStage4') }}</span>
                        </h5>
                    </template>

                    <div
                        v-if="!batteryGuardConfig.recharge_helper_enabled"
                        class="alert alert-secondary"
                        role="alert"
                        v-html="$t('batteryguardadmin.RechargeInfo')"
                    ></div>
                </CardElement>
            </template>

            <FormFooter @reload="getMetaData" />
        </form>
    </BasePage>
</template>

<script lang="ts">
import BasePage from '@/components/BasePage.vue';
import BootstrapAlert from '@/components/BootstrapAlert.vue';
import CardElement from '@/components/CardElement.vue';
import FormFooter from '@/components/FormFooter.vue';
import InputElement from '@/components/InputElement.vue';
import { authHeader, handleResponse } from '@/utils/authentication';
import { BIconInfoCircle } from 'bootstrap-icons-vue';
import { defineComponent } from 'vue';
import type { BatteryGuardConfig, BatteryGuardMetaData } from '@/types/BatteryGuardConfig';

export default defineComponent({
    components: {
        BasePage,
        BIconInfoCircle,
        BootstrapAlert,
        CardElement,
        FormFooter,
        InputElement,
    },
    data() {
        return {
            dataLoading: false,
            batteryGuardConfig: {} as BatteryGuardConfig,
            batteryGuardMetaData: {} as BatteryGuardMetaData,
            alertMessage: '',
            alertType: 'info',
            showAlert: false,
            configAlert: false,
        };
    },
    created() {
        this.getMetaData();
    },
    methods: {
        isStopThresholdAboveStart(startValue: number, stopValue: number): boolean {
            return typeof startValue === 'number' && typeof stopValue === 'number' && stopValue >= startValue;
        },
        isThresholdWarning(value: number, dplValue: number): boolean {
            return typeof value === 'number' && value <= dplValue;
        },
        getConfigHints(): { severity: string; subject: string }[] {
            const meta = this.batteryGuardMetaData;
            const hints = [];

            if (meta.battery_enabled !== true) {
                hints.push({ severity: 'requirement', subject: 'BatteryRequired' });
                this.configAlert = true;
            }

            return hints;
        },
        getMetaData() {
            this.dataLoading = true;
            fetch('/api/batteryguard/metadata', { headers: authHeader() })
                .then((response) => handleResponse(response, this.$emitter, this.$router))
                .then((data) => {
                    this.batteryGuardMetaData = data;
                    this.getConfigData();
                })
                .catch((error) => {
                    this.alertMessage = error.message || 'Failed to load metadata';
                    this.alertType = 'danger';
                    this.showAlert = true;
                    this.dataLoading = false;
                });
        },
        getConfigData() {
            fetch('/api/batteryguard/config', { headers: authHeader() })
                .then((response) => handleResponse(response, this.$emitter, this.$router))
                .then((data) => {
                    this.batteryGuardConfig = data;
                    this.dataLoading = false;
                })
                .catch((error) => {
                    this.alertMessage = error.message || 'Failed to load configuration';
                    this.alertType = 'danger';
                    this.showAlert = true;
                    this.dataLoading = false;
                });
        },
        saveConfig(e: Event) {
            e.preventDefault();

            const formData = new FormData();
            formData.append('data', JSON.stringify(this.batteryGuardConfig));

            fetch('/api/batteryguard/config', {
                method: 'POST',
                headers: authHeader(),
                body: formData,
            })
                .then((response) => handleResponse(response, this.$emitter, this.$router))
                .then((response) => {
                    this.alertMessage = response.message;
                    this.alertType = response.type;
                    this.showAlert = true;
                    window.scrollTo(0, 0);
                })
                .catch((error) => {
                    this.alertMessage = error.message || 'Failed to save configuration';
                    this.alertType = 'danger';
                    this.showAlert = true;
                    window.scrollTo(0, 0);
                });
        },
        checkOptionLimiter(): void {
            if (
                this.batteryGuardConfig.recharge_helper_enabled &&
                this.batteryGuardConfig.duration_stage1 > 0 &&
                !this.batteryGuardConfig.use_voltage_thresholds
            ) {
                this.batteryGuardConfig.low_voltage_limiter_enabled = false;
            }
        },
        updateDurationStage1(duration: number): void {
            const previousDuration = this.batteryGuardConfig.duration_stage1;
            this.batteryGuardConfig.duration_stage1 = duration;

            if (previousDuration === 0 && duration > 0 && this.batteryGuardConfig.voltage_drop_compensation_enabled) {
                this.batteryGuardConfig.use_voltage_thresholds = true;
            }
        },
        checkOptionThresholds(): void {
            if (
                this.batteryGuardConfig.voltage_drop_compensation_enabled &&
                this.batteryGuardConfig.low_voltage_limiter_enabled
            ) {
                this.batteryGuardConfig.use_voltage_thresholds = true;
            }
        },
    },
});
</script>

<style scoped>
.input-warning :deep(input) {
    background-color: #f8d7da;
    color: #212529;
}
</style>
