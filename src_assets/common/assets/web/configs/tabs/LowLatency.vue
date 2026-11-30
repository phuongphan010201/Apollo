<script setup>
// Apollo-LL: Smart Quality Auto + Audio Routing settings
import { ref } from 'vue'
import Checkbox from "../../Checkbox.vue";

const props = defineProps([
  'platform',
  'config'
])

const config = ref(props.config)
</script>

<template>
  <div id="low-latency" class="config-page">
    <!-- ================= Smart Quality Auto ================= -->
    <h3>{{ $t('config.sq_section') }}</h3>
    <p class="form-text">{{ $t('config.sq_section_desc') }}</p>

    <Checkbox class="mb-3"
              id="sq_enable"
              locale-prefix="config"
              v-model="config.sq_enable"
              default="true"
    ></Checkbox>

    <template v-if="config.sq_enable !== 'disabled'">
      <!-- Default mode -->
      <div class="mb-3">
        <label for="sq_default_mode" class="form-label">{{ $t('config.sq_default_mode') }}</label>
        <select id="sq_default_mode" class="form-select" v-model="config.sq_default_mode">
          <option value="off">{{ $t('config.sq_mode_off') }}</option>
          <option value="balanced">{{ $t('config.sq_mode_balanced') }}</option>
          <option value="aggressive">{{ $t('config.sq_mode_aggressive') }}</option>
        </select>
        <div class="form-text">{{ $t('config.sq_default_mode_desc') }}</div>
      </div>

      <Checkbox class="mb-3"
                id="sq_allow_client_override"
                locale-prefix="config"
                v-model="config.sq_allow_client_override"
                default="true"
      ></Checkbox>

      <!-- Limits -->
      <div class="mb-3">
        <label for="sq_min_bitrate_kbps" class="form-label">{{ $t('config.sq_min_bitrate_kbps') }}</label>
        <input type="number" min="500" max="500000" class="form-control" id="sq_min_bitrate_kbps" placeholder="3000"
               v-model="config.sq_min_bitrate_kbps" />
        <div class="form-text">{{ $t('config.sq_min_bitrate_kbps_desc') }}</div>
      </div>

      <div class="mb-3">
        <label for="sq_max_bitrate_kbps" class="form-label">{{ $t('config.sq_max_bitrate_kbps') }}</label>
        <input type="number" min="0" max="1000000" class="form-control" id="sq_max_bitrate_kbps" placeholder="0"
               v-model="config.sq_max_bitrate_kbps" />
        <div class="form-text">{{ $t('config.sq_max_bitrate_kbps_desc') }}</div>
      </div>

      <div class="mb-3">
        <label for="sq_min_fps" class="form-label">{{ $t('config.sq_min_fps') }}</label>
        <input type="number" min="10" max="240" class="form-control" id="sq_min_fps" placeholder="30"
               v-model="config.sq_min_fps" />
        <div class="form-text">{{ $t('config.sq_min_fps_desc') }}</div>
      </div>

      <div class="mb-3">
        <label for="sq_min_height" class="form-label">{{ $t('config.sq_min_height') }}</label>
        <input type="number" min="240" max="4320" class="form-control" id="sq_min_height" placeholder="540"
               v-model="config.sq_min_height" />
        <div class="form-text">{{ $t('config.sq_min_height_desc') }}</div>
      </div>

      <!-- Actuators -->
      <Checkbox class="mb-3"
                id="sq_dynamic_resolution"
                locale-prefix="config"
                v-model="config.sq_dynamic_resolution"
                default="true"
      ></Checkbox>

      <Checkbox class="mb-3"
                id="sq_dynamic_fec"
                locale-prefix="config"
                v-model="config.sq_dynamic_fec"
                default="true"
      ></Checkbox>

      <div class="mb-3" v-if="config.sq_dynamic_fec !== 'disabled'">
        <label class="form-label">{{ $t('config.sq_fec_range') }}</label>
        <div class="input-group">
          <input type="number" min="0" max="255" class="form-control" id="sq_fec_min" placeholder="5"
                 v-model="config.sq_fec_min" />
          <span class="input-group-text">–</span>
          <input type="number" min="0" max="255" class="form-control" id="sq_fec_max" placeholder="50"
                 v-model="config.sq_fec_max" />
          <span class="input-group-text">%</span>
        </div>
        <div class="form-text">{{ $t('config.sq_fec_range_desc') }}</div>
      </div>

      <Checkbox class="mb-3"
                id="sq_adaptive_pacing"
                locale-prefix="config"
                v-model="config.sq_adaptive_pacing"
                default="true"
      ></Checkbox>

      <Checkbox class="mb-3"
                id="sq_adaptive_preset"
                locale-prefix="config"
                v-model="config.sq_adaptive_preset"
                default="true"
      ></Checkbox>

      <div class="mb-3">
        <label for="sq_log_csv" class="form-label">{{ $t('config.sq_log_csv') }}</label>
        <input type="text" class="form-control" id="sq_log_csv" placeholder=""
               v-model="config.sq_log_csv" />
        <div class="form-text">{{ $t('config.sq_log_csv_desc') }}</div>
      </div>
    </template>

    <hr>

    <!-- ================= Audio routing ================= -->
    <h3>{{ $t('config.audio_routing_section') }}</h3>
    <p class="form-text">{{ $t('config.audio_routing_section_desc') }}</p>

    <div class="mb-3">
      <label for="audio_routing" class="form-label">{{ $t('config.audio_routing') }}</label>
      <select id="audio_routing" class="form-select" v-model="config.audio_routing">
        <option value="mixer">{{ $t('config.audio_routing_mixer') }}</option>
        <option value="legacy">{{ $t('config.audio_routing_legacy') }}</option>
      </select>
      <div class="form-text">{{ $t('config.audio_routing_desc') }}</div>
    </div>

    <div class="mb-3">
      <label for="audio_default_route" class="form-label">{{ $t('config.audio_default_route') }}</label>
      <select id="audio_default_route" class="form-select" v-model="config.audio_default_route">
        <option value="auto">{{ $t('config.audio_route_auto') }}</option>
        <option value="both">{{ $t('config.audio_route_both') }}</option>
        <option value="client">{{ $t('config.audio_route_client') }}</option>
        <option value="host">{{ $t('config.audio_route_host') }}</option>
      </select>
      <div class="form-text">{{ $t('config.audio_default_route_desc') }}</div>
    </div>

    <div class="mb-3">
      <label for="audio_host_volume" class="form-label">{{ $t('config.audio_host_volume') }}: {{ config.audio_host_volume }}%</label>
      <input type="range" min="0" max="100" class="form-range" id="audio_host_volume"
             v-model="config.audio_host_volume" />
      <div class="form-text">{{ $t('config.audio_host_volume_desc') }}</div>
    </div>

    <div class="mb-3">
      <label for="audio_host_render_device" class="form-label">{{ $t('config.audio_host_render_device') }}</label>
      <input type="text" class="form-control" id="audio_host_render_device" placeholder=""
             v-model="config.audio_host_render_device" />
      <div class="form-text">{{ $t('config.audio_host_render_device_desc') }}</div>
    </div>

    <div class="mb-3">
      <label for="audio_host_sync_delay" class="form-label">{{ $t('config.audio_host_sync_delay') }}</label>
      <input type="number" min="-1" max="500" class="form-control" id="audio_host_sync_delay" placeholder="0"
             v-model="config.audio_host_sync_delay" />
      <div class="form-text">{{ $t('config.audio_host_sync_delay_desc') }}</div>
    </div>

    <Checkbox class="mb-3"
              id="audio_virtual_sink_full_volume"
              locale-prefix="config"
              v-model="config.audio_virtual_sink_full_volume"
              default="true"
    ></Checkbox>
  </div>
</template>

<style scoped>
</style>
