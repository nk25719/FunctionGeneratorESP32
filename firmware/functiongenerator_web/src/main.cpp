#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <WiFiManager.h>
#include <Preferences.h>
#include <esp_timer.h>
#include <esp_adc_cal.h>
#include <driver/i2s.h>
#include <math.h>
#include "wavegen_page.h"
#include "dac_stream.h"

#if !defined(CONFIG_IDF_TARGET_ESP32) || defined(CONFIG_IDF_TARGET_ESP32S2)
#error "This multichannel scope branch is mapped for the classic ESP32 DevKit (esp32dev)."
#endif

// Pin selection follows the PlatformIO target: classic ESP32 uses GPIO25/26;
// ESP32-S2 uses GPIO17/18 for its built-in DAC channels.
static constexpr const char *FIRMWARE_BUILD_ID = "0.0.10";
static constexpr const char *PROGRAM_NAME = "Function Generator";
static constexpr const char *COMPILED_AT = __DATE__ " " __TIME__;
#if defined(CONFIG_IDF_TARGET_ESP32S2)
static constexpr const char *BOARD_TARGET_NAME = "ESP32-S2";
static constexpr uint8_t DAC_PINS[2] = {17, 18};
#elif defined(CONFIG_IDF_TARGET_ESP32)
static constexpr const char *BOARD_TARGET_NAME = "ESP32";
static constexpr uint8_t DAC_PINS[2] = {25, 26};
#else
#error "This project supports classic ESP32 and ESP32-S2 targets only."
#endif
static constexpr uint32_t SAMPLE_RATE_HZ = DAC_SAMPLE_RATE_HZ;
static constexpr uint8_t HEARTBEAT_LED_PIN = 2;
static constexpr uint8_t HEARTBEAT_PWM_CHANNEL = 0;
static constexpr uint32_t HEARTBEAT_BPM = 72;
static constexpr uint32_t HEARTBEAT_UPDATE_US = 10000;
static constexpr float DAC_FULL_SCALE_V = 3.3f;
static constexpr float MIN_FREQUENCY_HZ = 0.5f;
static constexpr float MAX_FREQUENCY_HZ = DAC_MAX_FREQUENCY_HZ;
static constexpr uint8_t ADC_INPUT_PINS[] = {32, 33, 34, 35, 36, 39};
static constexpr uint8_t ADC_SCOPE_CHANNELS = sizeof(ADC_INPUT_PINS) / sizeof(ADC_INPUT_PINS[0]);
static constexpr uint32_t ADC_DEFAULT_VREF_MV = 1100;
static esp_adc_cal_characteristics_t scopeAdcCalibration = {};
static constexpr uint16_t SCOPE_BUFFER_LENGTH = 256;
static constexpr uint16_t SCOPE_SAMPLE_PERIOD_MS = 5; // 200 frames/s across all ADC1 inputs
static constexpr uint8_t PWM_INPUT_PINS[] = {4, 13, 14, 16, 17, 18, 19, 21, 22, 23, 27, 32, 33, 34, 35, 36, 39};
static constexpr uint8_t PWM_SCOPE_CHANNELS = sizeof(PWM_INPUT_PINS) / sizeof(PWM_INPUT_PINS[0]);

enum FaultMode : uint8_t { FAULT_NONE, FAULT_MISSING_PULSE, FAULT_REDUCED_AMPLITUDE, FAULT_BASELINE_SHIFT, FAULT_DROPOUT };
struct FaultConfig { FaultMode mode; uint64_t expiresAtUs; uint32_t beatsSinceStart; bool active; bool skipCurrentBeat; };
struct EventRecord { uint32_t uptimeMs; uint8_t channel; char scenario[20]; char action[8]; };

struct ChannelConfig {
  char waveform[12];
  float frequencyHz;
  float amplitudePercent; // peak-to-peak span as a percentage of DAC full scale
  float offsetPercent;    // center voltage as a percentage of DAC full scale
  bool enabled;
};
struct PwmCapture {
  uint8_t pin;
  volatile bool enabled;
  volatile uint32_t lastRiseUs;
  volatile uint32_t periodUs;
  volatile uint32_t highUs;
  volatile uint32_t lastEdgeUs;
};

// Start both outputs disabled; enable a channel explicitly from the webpage.
static ChannelConfig channelConfig[2] = {
  {"ppg", 1.2f, 90.0f, 50.0f, false},
  {"ppg", 1.2f, 45.0f, 50.0f, false}
};
static FaultConfig faultConfig[2] = {};
static EventRecord eventLog[24] = {};
static uint8_t eventLogNext = 0;
static uint8_t eventLogCount = 0;
static portMUX_TYPE configMux = portMUX_INITIALIZER_UNLOCKED;
static esp_timer_handle_t heartbeatTimer = nullptr;
static volatile uint32_t sampleTicks = 0;
static volatile uint8_t lastDacCodes[2] = {0, 0};
static bool sampleTimerStarted = false;
static uint32_t streamWriteErrors = 0;
static float waveformTables[6][DAC_TABLE_SIZE];
static uint16_t scopeSamples[ADC_SCOPE_CHANNELS][SCOPE_BUFFER_LENGTH] = {};
static uint16_t scopeWriteIndex = 0;
static uint16_t scopeSampleCount = 0;
static portMUX_TYPE scopeMux = portMUX_INITIALIZER_UNLOCKED;
static PwmCapture pwmCapture[PWM_SCOPE_CHANNELS] = {
  {4, false, 0, 0, 0, 0}, {13, false, 0, 0, 0, 0},
  {14, false, 0, 0, 0, 0}, {16, false, 0, 0, 0, 0},
  {17, false, 0, 0, 0, 0}, {18, false, 0, 0, 0, 0},
  {19, false, 0, 0, 0, 0}, {21, false, 0, 0, 0, 0},
  {22, false, 0, 0, 0, 0}, {23, false, 0, 0, 0, 0},
  {27, false, 0, 0, 0, 0}, {32, false, 0, 0, 0, 0},
  {33, false, 0, 0, 0, 0}, {34, false, 0, 0, 0, 0},
  {35, false, 0, 0, 0, 0}, {36, false, 0, 0, 0, 0},
  {39, false, 0, 0, 0, 0}
};
static WebServer server(80);
static Preferences settingsStore;
static bool settingsDirty = false;
static uint32_t lastSettingsChangeMs = 0;

static const char *waveformForCommand(const String &command) {
  if (command == "a0") return "sine";
  if (command == "a1") return "square";
  if (command == "a2") return "triangle";
  if (command == "a3") return "sawtooth";
  if (command == "a4") return "ppg";
  if (command == "a5") return "dc";
  return nullptr;
}

static bool validWaveform(const String &waveform) {
  return waveform == "sine" || waveform == "square" ||
         waveform == "triangle" || waveform == "sawtooth" || waveform == "ppg" || waveform == "dc";
}

static void loadChannelSettings() {
  settingsStore.begin("wavegen", false);
  if (settingsStore.isKey("webpass")) settingsStore.remove("webpass");
  for (uint8_t i = 0; i < 2; ++i) {
    const String prefix = "ch" + String(i) + "_";
    const String savedWaveform = settingsStore.getString((prefix + "wave").c_str(), channelConfig[i].waveform);
    if (validWaveform(savedWaveform)) {
      strlcpy(channelConfig[i].waveform, savedWaveform.c_str(), sizeof(channelConfig[i].waveform));
    }
    channelConfig[i].frequencyHz = constrain(settingsStore.getFloat((prefix + "freq").c_str(), channelConfig[i].frequencyHz), MIN_FREQUENCY_HZ, MAX_FREQUENCY_HZ);
    channelConfig[i].amplitudePercent = constrain(settingsStore.getFloat((prefix + "amp").c_str(), channelConfig[i].amplitudePercent), 0.0f, 100.0f);
    channelConfig[i].offsetPercent = constrain(settingsStore.getFloat((prefix + "offset").c_str(), channelConfig[i].offsetPercent), 0.0f, 100.0f);
    // Never restore the enabled flag: outputs remain off after every reboot.
    channelConfig[i].enabled = false;
  }
}

static void saveChannelSettingsIfDue() {
  if (!settingsDirty || millis() - lastSettingsChangeMs < 1500) return;
  for (uint8_t i = 0; i < 2; ++i) {
    const String prefix = "ch" + String(i) + "_";
    settingsStore.putString((prefix + "wave").c_str(), channelConfig[i].waveform);
    settingsStore.putFloat((prefix + "freq").c_str(), channelConfig[i].frequencyHz);
    settingsStore.putFloat((prefix + "amp").c_str(), channelConfig[i].amplitudePercent);
    settingsStore.putFloat((prefix + "offset").c_str(), channelConfig[i].offsetPercent);
  }
  settingsDirty = false;
}

static void markSettingsDirty() {
  settingsDirty = true;
  lastSettingsChangeMs = millis();
}

static float gaussian(float x, float centre, float width) {
  const float z = (x - centre) / width;
  return expf(-0.5f * z * z);
}

// Port of the existing project's systolic peak, dicrotic feature, and small dip.
static float ppgWaveform(float p) {
  const float pulse = fmaxf(0.0f,
      gaussian(p, 0.18f, 0.065f)
    + 0.18f * gaussian(p, 0.43f, 0.025f)
    - 0.07f * gaussian(p, 0.48f, 0.030f));
  return 0.05f + 0.95f * fminf(1.0f, pulse);
}

static void onHeartbeatTimer(void *) {
  // Use elapsed time so delayed updates do not slow the heartbeat or accumulate drift.
  const uint64_t minuteUs = 60000000ULL;
  const uint64_t nowUs = static_cast<uint64_t>(esp_timer_get_time());
  const float beatPhase = static_cast<float>(((nowUs % minuteUs) * HEARTBEAT_BPM) % minuteUs) /
                          static_cast<float>(minuteUs);
  const float pulse = (ppgWaveform(beatPhase) - 0.05f) / 0.95f;
  ledcWrite(HEARTBEAT_PWM_CHANNEL, static_cast<uint8_t>(lroundf(10.0f + 245.0f * pulse)));
}

static void beginHeartbeat() {
  if (ledcSetup(HEARTBEAT_PWM_CHANNEL, 5000, 8) == 0) {
    Serial.println("Could not configure GPIO2 heartbeat PWM.");
    return;
  }
  ledcAttachPin(HEARTBEAT_LED_PIN, HEARTBEAT_PWM_CHANNEL);
  ledcWrite(HEARTBEAT_PWM_CHANNEL, 10);
  esp_timer_create_args_t args = {};
  args.callback = &onHeartbeatTimer;
  args.name = "led_heartbeat";
  args.dispatch_method = ESP_TIMER_TASK;
  esp_err_t result = esp_timer_create(&args, &heartbeatTimer);
  if (result == ESP_OK) result = esp_timer_start_periodic(heartbeatTimer, HEARTBEAT_UPDATE_US);
  if (result != ESP_OK) {
    Serial.printf("Could not start GPIO2 heartbeat (error %d).\n", result);
    if (heartbeatTimer) {
      esp_timer_delete(heartbeatTimer);
      heartbeatTimer = nullptr;
    }
    ledcWrite(HEARTBEAT_PWM_CHANNEL, 0);
    return;
  }
  Serial.println("GPIO2 LED heartbeat started at 72 BPM.");
}

static float normalizedWaveform(const char *waveform, float p) {
  if (strcmp(waveform, "square") == 0) return p < 0.5f ? 1.0f : 0.0f;
  if (strcmp(waveform, "triangle") == 0) return 1.0f - fabsf(2.0f * p - 1.0f);
  if (strcmp(waveform, "sawtooth") == 0) return p;
  if (strcmp(waveform, "ppg") == 0) return ppgWaveform(p);
  if (strcmp(waveform, "dc") == 0) return 0.5f;
  return 0.5f + 0.5f * sinf(2.0f * PI * p);
}

static uint8_t sampleToDacCode(const ChannelConfig &config, float wave) {
  const float center = (config.offsetPercent / 100.0f) * DAC_FULL_SCALE_V;
  const float peakToPeak = (config.amplitudePercent / 100.0f) * DAC_FULL_SCALE_V;
  float volts = center + peakToPeak * (wave - 0.5f);
  volts = constrain(volts, 0.0f, DAC_FULL_SCALE_V);
  return static_cast<uint8_t>(lroundf((volts / DAC_FULL_SCALE_V) * 255.0f));
}

static const char *const WAVEFORMS[] = {"sine", "square", "triangle", "sawtooth", "ppg", "dc"};

static uint8_t waveformIndex(const char *waveform) {
  for (uint8_t i = 0; i < 6; ++i) if (strcmp(waveform, WAVEFORMS[i]) == 0) return i;
  return 0;
}

// Only the producer task owns the phase accumulators and output lookup tables.
static void dacStreamTask(void *) {
  DacPhase oscillators[2];
  static uint8_t outputTables[2][DAC_TABLE_SIZE];
  ChannelConfig cached[2] = {};
  uint8_t codes[2] = {};
  uint32_t frames[DAC_BLOCK_FRAMES];
  while (true) {
    ChannelConfig local[2];
    FaultConfig faults[2];
    portENTER_CRITICAL(&configMux);
    memcpy(local, channelConfig, sizeof(local));
    memcpy(faults, faultConfig, sizeof(faults));
    portEXIT_CRITICAL(&configMux);
    const uint64_t nowUs = esp_timer_get_time();
    bool dropout[2], missing[2];
    uint8_t baseline[2];
    for (uint8_t i = 0; i < 2; ++i) {
      const bool active = faults[i].active && nowUs < faults[i].expiresAtUs;
      dropout[i] = active && faults[i].mode == FAULT_DROPOUT;
      missing[i] = active && faults[i].mode == FAULT_MISSING_PULSE && strcmp(local[i].waveform, "ppg") == 0;
      ChannelConfig effective = local[i];
      if (active && faults[i].mode == FAULT_REDUCED_AMPLITUDE) effective.amplitudePercent *= 0.5f;
      if (active && faults[i].mode == FAULT_BASELINE_SHIFT) effective.offsetPercent = fminf(100.0f, effective.offsetPercent + 10.0f);
      if (strcmp(cached[i].waveform, effective.waveform) != 0 ||
          cached[i].amplitudePercent != effective.amplitudePercent || cached[i].offsetPercent != effective.offsetPercent) {
        const uint8_t shape = waveformIndex(effective.waveform);
        for (uint16_t j = 0; j < DAC_TABLE_SIZE; ++j) outputTables[i][j] = sampleToDacCode(effective, waveformTables[shape][j]);
        cached[i] = effective;
      }
      oscillators[i].setFrequency(local[i].frequencyHz);
      baseline[i] = sampleToDacCode(effective, 0.05f);
    }
    for (uint16_t frame = 0; frame < DAC_BLOCK_FRAMES; ++frame) {
      for (uint8_t i = 0; i < 2; ++i) {
        codes[i] = !local[i].enabled || dropout[i] ? 0 :
                   missing[i] && faults[i].skipCurrentBeat ? baseline[i] : outputTables[i][oscillators[i].index()];
        if (local[i].enabled && oscillators[i].advance() && missing[i]) {
          ++faults[i].beatsSinceStart;
          faults[i].skipCurrentBeat = (faults[i].beatsSinceStart % 3U) == 0U;
        }
      }
      frames[frame] = packDacFrame(codes[0], codes[1]);
    }
    size_t written = 0;
    const esp_err_t result = i2s_write(I2S_NUM_0, frames, sizeof(frames), &written, pdMS_TO_TICKS(100));
    portENTER_CRITICAL(&configMux);
    sampleTicks += written / sizeof(uint32_t);
    lastDacCodes[0] = codes[0]; lastDacCodes[1] = codes[1];
    for (uint8_t i = 0; i < 2; ++i) {
      if (missing[i] && faultConfig[i].active && faultConfig[i].mode == FAULT_MISSING_PULSE &&
          faultConfig[i].expiresAtUs == faults[i].expiresAtUs) {
        faultConfig[i].beatsSinceStart = faults[i].beatsSinceStart;
        faultConfig[i].skipCurrentBeat = faults[i].skipCurrentBeat;
      }
    }
    if (result != ESP_OK || written != sizeof(frames)) {
      ++streamWriteErrors;
      sampleTimerStarted = false;
      lastDacCodes[0] = 0; lastDacCodes[1] = 0;
    }
    portEXIT_CRITICAL(&configMux);
    if (result != ESP_OK || written != sizeof(frames)) {
      i2s_stop(I2S_NUM_0);
      i2s_set_dac_mode(I2S_DAC_CHANNEL_DISABLE);
      dacWrite(DAC_PINS[0], 0); dacWrite(DAC_PINS[1], 0);
      Serial.printf("DAC stream stopped after write error %d (%u bytes).\n", result, static_cast<unsigned>(written));
      vTaskDelete(nullptr);
      return;
    }
  }
}

static void beginDacStream() {
  for (uint8_t shape = 0; shape < 6; ++shape) {
    for (uint16_t j = 0; j < DAC_TABLE_SIZE; ++j) waveformTables[shape][j] = normalizedWaveform(WAVEFORMS[shape], static_cast<float>(j) / DAC_TABLE_SIZE);
  }
  i2s_config_t config = {};
  config.mode = static_cast<i2s_mode_t>(I2S_MODE_MASTER | I2S_MODE_TX | I2S_MODE_DAC_BUILT_IN);
  config.sample_rate = SAMPLE_RATE_HZ;
  config.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
  config.channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT;
  config.communication_format = I2S_COMM_FORMAT_STAND_MSB;
  config.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
  config.dma_buf_count = 4;
  config.dma_buf_len = DAC_BLOCK_FRAMES;
  config.use_apll = false;
  config.tx_desc_auto_clear = true;
  esp_err_t result = i2s_driver_install(I2S_NUM_0, &config, 0, nullptr);
  if (result != ESP_OK) {
    Serial.printf("Could not install DAC DMA driver (error %d).\n", result);
    return;
  }
  result = i2s_zero_dma_buffer(I2S_NUM_0);
  if (result == ESP_OK) result = i2s_set_dac_mode(I2S_DAC_CHANNEL_BOTH_EN);
  if (result == ESP_OK) {
    sampleTimerStarted = true;
    if (xTaskCreatePinnedToCore(dacStreamTask, "dac_stream", 4096, nullptr, 3, nullptr, 1) == pdPASS) {
      Serial.printf("DAC I2S DMA stream started at %lu frames/s per channel.\n", static_cast<unsigned long>(SAMPLE_RATE_HZ));
      return;
    }
    sampleTimerStarted = false;
    result = ESP_ERR_NO_MEM;
  }
  i2s_stop(I2S_NUM_0);
  i2s_set_dac_mode(I2S_DAC_CHANNEL_DISABLE);
  i2s_driver_uninstall(I2S_NUM_0);
  dacWrite(DAC_PINS[0], 0); dacWrite(DAC_PINS[1], 0);
  Serial.printf("Could not start DAC stream (error %d).\n", result);
}

static void scopeSamplerTask(void *) {
  TickType_t wakeTime = xTaskGetTickCount();
  const TickType_t periodTicks = pdMS_TO_TICKS(SCOPE_SAMPLE_PERIOD_MS);
  while (true) {
    uint16_t frame[ADC_SCOPE_CHANNELS];
    for (uint8_t i = 0; i < ADC_SCOPE_CHANNELS; ++i) {
      frame[i] = static_cast<uint16_t>(analogRead(ADC_INPUT_PINS[i]));
    }
    portENTER_CRITICAL(&scopeMux);
    for (uint8_t i = 0; i < ADC_SCOPE_CHANNELS; ++i) {
      scopeSamples[i][scopeWriteIndex] = frame[i];
    }
    scopeWriteIndex = (scopeWriteIndex + 1) % SCOPE_BUFFER_LENGTH;
    if (scopeSampleCount < SCOPE_BUFFER_LENGTH) ++scopeSampleCount;
    portEXIT_CRITICAL(&scopeMux);
    vTaskDelayUntil(&wakeTime, periodTicks);
  }
}

static void IRAM_ATTR pwmCaptureIsr(void *argument) {
  PwmCapture *capture = static_cast<PwmCapture *>(argument);
  if (!capture || !capture->enabled) return;
  const uint32_t nowUs = static_cast<uint32_t>(micros());
  const bool isHigh = digitalRead(capture->pin) == HIGH;
  if (isHigh) {
    const uint32_t previousRise = capture->lastRiseUs;
    if (previousRise != 0) capture->periodUs = nowUs - previousRise;
    capture->lastRiseUs = nowUs;
  } else {
    const uint32_t rise = capture->lastRiseUs;
    if (rise != 0) capture->highUs = nowUs - rise;
  }
  capture->lastEdgeUs = nowUs;
}

static void handleScopeRead() {
  const bool reportMillivolts = server.arg("unit") == "mV";
  static uint16_t local[ADC_SCOPE_CHANNELS][SCOPE_BUFFER_LENGTH];
  uint16_t count;
  uint16_t writeIndex;
  portENTER_CRITICAL(&scopeMux);
  count = scopeSampleCount;
  writeIndex = scopeWriteIndex;
  memcpy(local, scopeSamples, sizeof(local));
  portEXIT_CRITICAL(&scopeMux);

  String json;
  json.reserve(12000);
  json = "{\"sampleRateHzPerChannel\":";
  json += String(1000 / SCOPE_SAMPLE_PERIOD_MS);
  json += ",\"sampleCount\":";
  json += String(count);
  json += ",\"bufferCapacity\":";
  json += String(SCOPE_BUFFER_LENGTH);
  json += ",\"pins\":[";
  for (uint8_t i = 0; i < ADC_SCOPE_CHANNELS; ++i) {
    if (i) json += ',';
    json += String(ADC_INPUT_PINS[i]);
  }
  json += "],\"channels\":[";
  const uint16_t first = count == SCOPE_BUFFER_LENGTH ? writeIndex : 0;
  for (uint8_t channel = 0; channel < ADC_SCOPE_CHANNELS; ++channel) {
    if (channel) json += ',';
    json += "{\"pin\":";
    json += String(ADC_INPUT_PINS[channel]);
    json += ",\"samples\":[";
    for (uint16_t sample = 0; sample < count; ++sample) {
      if (sample) json += ',';
      const uint16_t raw = local[channel][(first + sample) % SCOPE_BUFFER_LENGTH];
      json += String(reportMillivolts ? esp_adc_cal_raw_to_voltage(raw, &scopeAdcCalibration) : raw);
    }
    json += "]}";
  }
  json += "]}";
  server.send(200, "application/json", json);
}

static void handlePwmRead() {
  const uint32_t nowUs = static_cast<uint32_t>(esp_timer_get_time());
  String json;
  json.reserve(1800);
  json = "{\"channels\":[";
  for (uint8_t i = 0; i < PWM_SCOPE_CHANNELS; ++i) {
    if (i) json += ',';
    const PwmCapture &capture = pwmCapture[i];
    const uint32_t period = capture.periodUs;
    const uint32_t high = capture.highUs;
    const uint32_t age = nowUs - capture.lastEdgeUs;
    const bool valid = capture.enabled && period > 0 && age < 3000000UL;
    json += "{\"pin\":";
    json += String(capture.pin);
    json += ",\"enabled\":";
    json += capture.enabled ? "true" : "false";
    json += ",\"valid\":";
    json += valid ? "true" : "false";
    json += ",\"frequencyHz\":";
    json += valid ? String(1000000.0f / period, 2) : String("null");
    json += ",\"dutyPercent\":";
    json += valid ? String((100.0f * high) / period, 1) : String("null");
    json += "}";
  }
  json += "]}";
  server.send(200, "application/json", json);
}

static void handlePwmConfig() {
  if (!server.hasArg("channel") || !server.hasArg("enabled")) {
    server.send(400, "application/json", "{\"error\":\"Missing channel or enabled flag\"}");
    return;
  }
  const int index = server.arg("channel").toInt();
  if (index < 0 || index >= PWM_SCOPE_CHANNELS) {
    server.send(400, "application/json", "{\"error\":\"PWM channel index out of range\"}");
    return;
  }
  PwmCapture &capture = pwmCapture[index];
  const bool enabled = server.arg("enabled") == "1";
  if (capture.enabled == enabled) {
    server.send(200, "application/json", "{\"ok\":true}");
    return;
  }
  if (capture.enabled) detachInterrupt(capture.pin);
  capture.enabled = false;
  capture.lastRiseUs = 0;
  capture.periodUs = 0;
  capture.highUs = 0;
  capture.lastEdgeUs = 0;
  if (enabled) {
    pinMode(capture.pin, INPUT);
    capture.enabled = true;
    attachInterruptArg(capture.pin, pwmCaptureIsr, &capture, CHANGE);
  }
  server.send(200, "application/json", "{\"ok\":true}");
}
// Wi-Fi SSIDs may contain quotes, backslashes, and JSON control characters.
static String jsonString(const String &value) {
  static const char hex[] = "0123456789abcdef";
  String result = "\"";
  for (size_t i = 0; i < value.length(); ++i) {
    const uint8_t ch = static_cast<uint8_t>(value[i]);
    if (ch == '"' || ch == '\\') {
      result += '\\';
      result += static_cast<char>(ch);
    } else if (ch < 0x20) {
      result += "\\u00";
      result += hex[ch >> 4];
      result += hex[ch & 0x0f];
    } else {
      result += static_cast<char>(ch);
    }
  }
  result += '"';
  return result;
}

static void handleState() {
  ChannelConfig local[2];
  portENTER_CRITICAL(&configMux);
  local[0] = channelConfig[0];
  local[1] = channelConfig[1];
  const uint32_t localSampleTicks = sampleTicks;
  const bool streamRunning = sampleTimerStarted;
  const uint32_t writeErrors = streamWriteErrors;
  const uint8_t codes[2] = {lastDacCodes[0], lastDacCodes[1]};
  portEXIT_CRITICAL(&configMux);

  const bool wifiConnected = WiFi.status() == WL_CONNECTED;
  String json = "{\"firmware\":" + jsonString(FIRMWARE_BUILD_ID) +
                ",\"programName\":" + jsonString(PROGRAM_NAME) +
                ",\"compiledAt\":" + jsonString(COMPILED_AT) +
                ",\"macAddress\":" + jsonString(WiFi.macAddress()) +
                ",\"wifiConnected\":" + String(wifiConnected ? "true" : "false") +
                ",\"wifiSsid\":" + jsonString(wifiConnected ? WiFi.SSID() : String("")) +
                ",\"timerRunning\":" + String(streamRunning ? "true" : "false") +
                ",\"timerTicks\":" + String(localSampleTicks) +
                ",\"sampleRateHz\":" + String(SAMPLE_RATE_HZ) +
                ",\"outputDriver\":\"i2s-dma\",\"streamWriteErrors\":" + String(writeErrors) +
                ",\"maxFrequencyHz\":" + String(MAX_FREQUENCY_HZ, 1) +
                ",\"pins\":[" + String(DAC_PINS[0]) + "," + String(DAC_PINS[1]) +
                "],\"dacCodes\":[" + String(codes[0]) + "," + String(codes[1]) +
                "],\"channels\":[";
  for (uint8_t i = 0; i < 2; ++i) {
    if (i) json += ',';
    json += "{\"waveform\":\"" + String(local[i].waveform) +
            "\",\"frequency\":" + String(local[i].frequencyHz, 1) +
            ",\"amplitude\":" + String(local[i].amplitudePercent, 0) +
            ",\"offset\":" + String(local[i].offsetPercent, 0) +
            ",\"enabled\":" + String(local[i].enabled ? "true" : "false") + "}";
  }
  json += "]}";
  server.send(200, "application/json", json);
}

static void handleChannelUpdate() {
  if (!server.hasArg("channel")) {
    server.send(400, "application/json", "{\"error\":\"Missing channel\"}");
    return;
  }
  const int index = server.arg("channel").toInt();
  if (index < 0 || index > 1) {
    server.send(400, "application/json", "{\"error\":\"Channel must be 0 or 1\"}");
    return;
  }

  ChannelConfig updated;
  portENTER_CRITICAL(&configMux);
  updated = channelConfig[index];
  portEXIT_CRITICAL(&configMux);

  if (server.hasArg("command")) {
    const char *wave = waveformForCommand(server.arg("command"));
    if (wave == nullptr) {
      server.send(400, "application/json", R"json({"error":"Use command a0 through a5"})json");
      return;
    }
    strlcpy(updated.waveform, wave, sizeof(updated.waveform));
  } else if (server.hasArg("waveform")) {
    const String wave = server.arg("waveform");
    if (!validWaveform(wave)) {
      server.send(400, "application/json", R"json({"error":"Unsupported waveform"})json");
      return;
    }
    strlcpy(updated.waveform, wave.c_str(), sizeof(updated.waveform));
  }
  if (server.hasArg("frequency")) {
    const float frequency = server.arg("frequency").toFloat();
    if (!isfinite(frequency) || frequency < MIN_FREQUENCY_HZ || frequency > MAX_FREQUENCY_HZ) {
      server.send(400, "application/json", "{\"error\":\"Frequency must be 0.5 to 20000 Hz\"}");
      return;
    }
    updated.frequencyHz = frequency;
  }
  if (server.hasArg("amplitude")) {
    const float amplitude = server.arg("amplitude").toFloat();
    if (!isfinite(amplitude) || amplitude < 0.0f || amplitude > 100.0f) {
      server.send(400, "application/json", "{\"error\":\"Amplitude must be 0 to 100 percent\"}");
      return;
    }
    updated.amplitudePercent = amplitude;
  }
  if (server.hasArg("offset")) {
    const float offset = server.arg("offset").toFloat();
    if (!isfinite(offset) || offset < 0.0f || offset > 100.0f) {
      server.send(400, "application/json", "{\"error\":\"Offset must be 0 to 100 percent\"}");
      return;
    }
    updated.offsetPercent = offset;
  }
  if (server.hasArg("enabled")) updated.enabled = server.arg("enabled") == "1";

  portENTER_CRITICAL(&configMux);
  channelConfig[index] = updated;
  portEXIT_CRITICAL(&configMux);
  markSettingsDirty();

  ChannelConfig applied;
  portENTER_CRITICAL(&configMux);
  applied = channelConfig[index];
  portEXIT_CRITICAL(&configMux);
  Serial.printf("Web update CH%d: enabled=%d waveform=%s freq=%.1fHz amp=%.0f%% offset=%.0f%%\n",
                index + 1, applied.enabled, applied.waveform, applied.frequencyHz,
                applied.amplitudePercent, applied.offsetPercent);
  String response = "{\"ok\":true,\"channel\":" + String(index) +
                    ",\"waveform\":\"" + String(applied.waveform) +
                    "\",\"frequency\":" + String(applied.frequencyHz, 1) +
                    ",\"amplitude\":" + String(applied.amplitudePercent, 0) +
                    ",\"offset\":" + String(applied.offsetPercent, 0) +
                    ",\"enabled\":" + String(applied.enabled ? "true" : "false") + "}";
  server.send(200, "application/json", response);
}

static const char *faultName(FaultMode mode) {
  switch (mode) {
    case FAULT_MISSING_PULSE: return "missing_pulse";
    case FAULT_REDUCED_AMPLITUDE: return "reduced_amplitude";
    case FAULT_BASELINE_SHIFT: return "baseline_shift";
    case FAULT_DROPOUT: return "dropout";
    default: return "none";
  }
}

static void recordFaultEvent(uint8_t channel, FaultMode mode, const char *action) {
  EventRecord &event = eventLog[eventLogNext];
  event.uptimeMs = millis();
  event.channel = channel + 1;
  strlcpy(event.scenario, faultName(mode), sizeof(event.scenario));
  strlcpy(event.action, action, sizeof(event.action));
  eventLogNext = (eventLogNext + 1) % 24;
  if (eventLogCount < 24) ++eventLogCount;
}

static void handleFaultUpdate() {
  if (!server.hasArg("channel") || !server.hasArg("mode")) {
    server.send(400, "application/json", "{\"error\":\"Missing channel or mode\"}");
    return;
  }
  const int index = server.arg("channel").toInt();
  if (index < 0 || index > 1) {
    server.send(400, "application/json", "{\"error\":\"Channel must be 0 or 1\"}");
    return;
  }
  const String requested = server.arg("mode");
  FaultMode mode = FAULT_NONE;
  if (requested == "missing_pulse") mode = FAULT_MISSING_PULSE;
  else if (requested == "reduced_amplitude") mode = FAULT_REDUCED_AMPLITUDE;
  else if (requested == "baseline_shift") mode = FAULT_BASELINE_SHIFT;
  else if (requested == "dropout") mode = FAULT_DROPOUT;
  else if (requested != "none") {
    server.send(400, "application/json", "{\"error\":\"Unsupported fault mode\"}");
    return;
  }
  uint32_t durationSeconds = 0;
  if (mode != FAULT_NONE) {
    portENTER_CRITICAL(&configMux);
    const bool outputEnabled = channelConfig[index].enabled;
    portEXIT_CRITICAL(&configMux);
    if (!outputEnabled) {
      server.send(409, "application/json", "{\"error\":\"Enable this output before starting a fault scenario\"}");
      return;
    }
    durationSeconds = server.arg("duration").toInt();
    if (durationSeconds < 1 || durationSeconds > 600) {
      server.send(400, "application/json", "{\"error\":\"Duration must be 1 to 600 seconds\"}");
      return;
    }
    if (mode == FAULT_MISSING_PULSE) {
      portENTER_CRITICAL(&configMux);
      const bool isPpg = strcmp(channelConfig[index].waveform, "ppg") == 0;
      portEXIT_CRITICAL(&configMux);
      if (!isPpg) {
        server.send(400, "application/json", "{\"error\":\"Missing pulse requires PPG waveform\"}");
        return;
      }
    }
  }
  portENTER_CRITICAL(&configMux);
  faultConfig[index].mode = mode;
  faultConfig[index].active = mode != FAULT_NONE;
  faultConfig[index].expiresAtUs = esp_timer_get_time() + static_cast<uint64_t>(durationSeconds) * 1000000ULL;
  faultConfig[index].beatsSinceStart = 0;
  faultConfig[index].skipCurrentBeat = false;
  portEXIT_CRITICAL(&configMux);
  recordFaultEvent(index, mode, mode == FAULT_NONE ? "stopped" : "started");
  server.send(200, "application/json", "{\"ok\":true}");
}

static void handleFaultEvents() {
  String json = "{\"events\":[";
  const uint8_t first = (eventLogNext + 24 - eventLogCount) % 24;
  for (uint8_t i = 0; i < eventLogCount; ++i) {
    if (i) json += ',';
    const EventRecord &event = eventLog[(first + i) % 24];
    json += "{\"uptimeMs\":";
    json += String(event.uptimeMs);
    json += ",\"channel\":";
    json += String(event.channel);
    json += ",\"scenario\":\"";
    json += event.scenario;
    json += "\",\"action\":\"";
    json += event.action;
    json += "\"}";
  }
  json += "]}";
  server.send(200, "application/json", json);
}

static void serviceFaultTimers() {
  const uint64_t nowUs = esp_timer_get_time();
  for (uint8_t i = 0; i < 2; ++i) {
    FaultMode expiredMode = FAULT_NONE;
    portENTER_CRITICAL(&configMux);
    if (faultConfig[i].active && nowUs >= faultConfig[i].expiresAtUs) {
      expiredMode = faultConfig[i].mode;
      faultConfig[i].active = false;
      faultConfig[i].mode = FAULT_NONE;
    }
    portEXIT_CRITICAL(&configMux);
    if (expiredMode != FAULT_NONE) recordFaultEvent(i, expiredMode, "ended");
  }
}

static uint8_t serialTargetChannel = 0;
static char serialBuffer[24];
static size_t serialBufferLength = 0;

static void processSerialCommand() {
  serialBuffer[serialBufferLength] = '\0';
  String command(serialBuffer);
  command.trim();
  command.toLowerCase();
  serialBufferLength = 0;
  if (command.length() == 0) return;

  if (command == "ch1" || command == "ch2") {
    serialTargetChannel = (command == "ch1") ? 0 : 1;
    Serial.printf("Serial target: Channel %u (GPIO%u)\n", serialTargetChannel + 1, DAC_PINS[serialTargetChannel]);
    return;
  }

  const char *wave = waveformForCommand(command);
  if (wave == nullptr) {
    Serial.println("Commands: ch1/ch2 select output; a0=sine, a1=square, a2=triangle, a3=sawtooth, a4=PPG, a5=DC");
    return;
  }
  ChannelConfig updated;
  portENTER_CRITICAL(&configMux);
  updated = channelConfig[serialTargetChannel];
  portEXIT_CRITICAL(&configMux);
  strlcpy(updated.waveform, wave, sizeof(updated.waveform));
  portENTER_CRITICAL(&configMux);
  channelConfig[serialTargetChannel] = updated;
  portEXIT_CRITICAL(&configMux);
  markSettingsDirty();
  Serial.printf("Channel %u waveform: %s\n", serialTargetChannel + 1, wave);
}

static void serviceSerial() {
  while (Serial.available() > 0) {
    const char ch = static_cast<char>(Serial.read());
    if (ch == '\r' || ch == '\n') {
      processSerialCommand();
    } else if (serialBufferLength < sizeof(serialBuffer) - 1) {
      serialBuffer[serialBufferLength++] = ch;
    }
  }
}

static void beginWebServer() {
  server.on("/", HTTP_GET, []() { server.send_P(200, "text/html; charset=utf-8", INDEX_HTML); });
  server.on("/api/state", HTTP_GET, handleState);
  server.on("/api/channel", HTTP_POST, handleChannelUpdate);
  server.on("/api/scope", HTTP_GET, handleScopeRead);
  server.on("/api/pwm", HTTP_GET, handlePwmRead);
  server.on("/api/pwm/config", HTTP_POST, handlePwmConfig);
  server.on("/api/fault", HTTP_POST, handleFaultUpdate);
  server.on("/api/events", HTTP_GET, handleFaultEvents);
  server.onNotFound([]() { server.send(404, "text/plain", "Not found"); });
  server.begin();
  Serial.println("Web server started.");
}

void setup() {
  Serial.begin(115200);
  delay(250);
  Serial.println();
  Serial.print(BOARD_TARGET_NAME);
  Serial.println(" Function Generator (dual-channel)");
  Serial.print("DAC1 GPIO");
  Serial.print(DAC_PINS[0]);
  Serial.print(" / DAC2 GPIO");
  Serial.println(DAC_PINS[1]);
  Serial.println("Serial: send ch1/ch2 then a0-a5 to select waveform.");
  loadChannelSettings();
  Serial.println("Saved waveform settings loaded; outputs remain disabled.");

  analogReadResolution(12);
  analogSetAttenuation(ADC_11db);
  esp_adc_cal_characterize(ADC_UNIT_1, ADC_ATTEN_DB_12, ADC_WIDTH_BIT_12,
                           ADC_DEFAULT_VREF_MV, &scopeAdcCalibration);
  for (uint8_t i = 0; i < ADC_SCOPE_CHANNELS; ++i) pinMode(ADC_INPUT_PINS[i], INPUT);

  // Hold both outputs at zero until the user enables them from the webpage.
  dacWrite(DAC_PINS[0], 0);
  dacWrite(DAC_PINS[1], 0);

  beginHeartbeat();

  WiFi.mode(WIFI_STA);
  String setupApName = "ESP32_" + WiFi.macAddress();
  setupApName.replace(":", "");
  Serial.print("Setup AP: ");
  Serial.print(setupApName);
  Serial.println(" (no password)");
  WiFiManager wifiManager;
  wifiManager.setConfigPortalTimeout(180);
  if (!wifiManager.autoConnect(setupApName.c_str())) {
    Serial.println("Wi-Fi setup timed out. Restarting; reconnect to the setup network to try again.");
    delay(500);
    ESP.restart();
  }
  Serial.print("Connected to Wi-Fi. Open http://");
  Serial.println(WiFi.localIP());

  beginWebServer();

  beginDacStream();

  const BaseType_t scopeTaskResult = xTaskCreatePinnedToCore(
      scopeSamplerTask, "scope_adc", 4096, nullptr, 2, nullptr, 1);
  if (scopeTaskResult != pdPASS) Serial.println("Could not start ADC scope sampling task.");
  else Serial.printf("ADC scope active: %u ADC1 channels at %lu frames/s each.\n",
                     ADC_SCOPE_CHANNELS, static_cast<unsigned long>(1000 / SCOPE_SAMPLE_PERIOD_MS));
}

void loop() {
  serviceSerial();
  server.handleClient();
  saveChannelSettingsIfDue();
  serviceFaultTimers();
  delay(1);
}



