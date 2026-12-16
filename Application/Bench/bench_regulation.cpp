#include "Application/Bench/bench_regulation.hpp"

#include "Application/Control/rst_controller.hpp"
#include "Drivers/Valve/Valve.hpp"

#include "main.h"
#include "stm32h7xx_hal.h"
#include "usbd_cdc_if.h"

#include <cctype>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstring>

extern "C" TIM_HandleTypeDef htim4;
extern "C" ADC_HandleTypeDef hadc3;
extern "C" USBD_HandleTypeDef hUsbDeviceHS;

namespace {

// ---------------------------------------------------------------------------
// Bench parameters
// ---------------------------------------------------------------------------

// Regulation setpoint (replaces config TargetPressureFuel on the bench).
constexpr float TARGET_PRESSURE_BAR = 33.3f;

// Full scale of the bench pressure signal: 0 V = 0 bar, 5 V = P_MAX_BAR.
constexpr float P_MAX_BAR = 100.0f;

// Pressurization phase, same logic as PRESSURIZE_ON in prc_state.cpp: fixed
// ball valve opening (RampBVOpeningFuel) until the tank pressure reaches the
// exit threshold (MinFuelNominalPressure, i.e. setpoint - 0.1 bar), then
// closed-loop regulation.
constexpr float RAMP_BV_OPENING_PCT = 30.0f;
constexpr float RAMP_EXIT_BAR       = TARGET_PRESSURE_BAR - 0.1f;

// Safe position at boot, before start and after stop. set_position() clamps
// it to its 15 % lower bound.
constexpr float SAFE_POSITION_PCT = 0.0f;

// Regulation period. The RST polynomials are designed for Ts = 10 ms.
constexpr uint32_t PERIOD_MS = 10;

// Analog input: PT1000-1 connector (PC0, ADC3 channel 10), fed through an
// external divider (1 kOhm in series, 470 Ohm to GND). The on-board PT1000
// pull-up makes the transfer affine, so it is calibrated on two points:
// raw ADC value with 0 V and with 5 V on the bench output. These are the
// boot defaults, computed for a 1.1 kOhm pull-up to 3.3 V; replace them
// with measured values. The "cal0"/"cal5" USB commands override them in RAM
// until the next reset.
constexpr uint32_t PRESSURE_ADC_CHANNEL = ADC_CHANNEL_10;
constexpr float    ADC_RAW_AT_0V        = 14758.0f;
constexpr float    ADC_RAW_AT_5V        = 39356.0f;
constexpr uint32_t ADC_SAMPLING_TIME    = ADC_SAMPLETIME_64CYCLES_5;
constexpr uint32_t ADC_OVERSAMPLING     = 16; // conversions averaged per period
constexpr uint32_t ADC_POLL_TIMEOUT_MS  = 2;

// Moving average on the raw pressure reading, in periods (4 x 10 ms = 40 ms).
constexpr size_t PRESSURE_AVG_SIZE = 4;

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

enum class Phase : uint8_t { Idle, Priming, Ramp, Regulate };

const char *PhaseName(Phase phase) {
  switch (phase) {
    case Phase::Idle:     return "IDLE";
    case Phase::Priming:  return "PRIMING";
    case Phase::Ramp:     return "RAMP";
    case Phase::Regulate: return "REGULATE";
    default:              return "?";
  }
}

Phase g_phase = Phase::Idle;

float g_r[prc::kRstNR_V] = {0};
float g_s[prc::kRstNS_V] = {0};
float g_t[prc::kRstNT_V] = {0};
prc::RstController g_rst(g_r, g_s, g_t);

float  g_avg_buf[PRESSURE_AVG_SIZE] = {0}; // raw ADC values
size_t g_avg_count = 0;
size_t g_avg_index = 0;

// Active two-point calibration (RAM only, reset to the defaults at boot).
// Invariant: g_cal_raw_5v > g_cal_raw_0v.
float g_cal_raw_0v = ADC_RAW_AT_0V;
float g_cal_raw_5v = ADC_RAW_AT_5V;

float    g_raw_avg       = 0.0f; // filtered raw ADC value
float    g_pressure_bar  = 0.0f; // filtered
float    g_applied_pct   = 0.0f; // after the driver's 15-75 % clamp
uint32_t g_next_ms       = 0;
uint32_t g_overruns      = 0;
uint32_t g_max_iter_us   = 0;
uint32_t g_adc_errors    = 0;
uint32_t g_tx_dropped    = 0;

// USB command line. Written from the USB interrupt, read in bench_tick().
char          g_rx_line[32];
size_t        g_rx_len = 0;
char          g_cmd[32];
volatile bool g_cmd_ready = false;

// CDC_Transmit_HS() does not copy its buffer: it must stay untouched until
// the transfer completes (TxState back to 0).
char g_tx_buf[256];

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

void OnValveChange(float old_open, float new_open) {
  (void)old_open;
  g_applied_pct = new_open;
}

// Built on first call, from bench_init() after MX_TIM4_Init(): the
// constructor starts the PWM, so this must not be a global object.
ServoBallValve &BallValve() {
  static ServoBallValve valve({
    .htim    = &htim4,
    .channel = TIM_CHANNEL_3,
    .name    = "PWM_BV",
  });
  return valve;
}

// dither=false everywhere: the dither blocks for 120 ms.
void SetValve(float percent_open) {
  BallValve().set_position(percent_open, false);
}

void EnableCycleCounter() {
  CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
  DWT->LAR = 0xC5ACCE55; // unlock, required on Cortex-M7
  DWT->CYCCNT = 0;
  DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
}

bool ConfigurePressureAdc() {
  if (HAL_ADCEx_Calibration_Start(&hadc3, ADC_CALIB_OFFSET_LINEARITY, ADC_SINGLE_ENDED) != HAL_OK) {
    return false;
  }
  ADC_ChannelConfTypeDef sConfig = {};
  sConfig.Channel                = PRESSURE_ADC_CHANNEL;
  sConfig.Rank                   = ADC_REGULAR_RANK_1;
  sConfig.SamplingTime           = ADC_SAMPLING_TIME;
  sConfig.SingleDiff             = ADC_SINGLE_ENDED;
  sConfig.OffsetNumber           = ADC_OFFSET_NONE;
  sConfig.Offset                 = 0;
  sConfig.OffsetSignedSaturation = DISABLE;
  return HAL_ADC_ConfigChannel(&hadc3, &sConfig) == HAL_OK;
}

// Averaged raw ADC value over ADC_OVERSAMPLING single conversions.
bool ReadPressureRaw(float *raw_out) {
  uint32_t sum = 0;
  for (uint32_t i = 0; i < ADC_OVERSAMPLING; ++i) {
    if (HAL_ADC_Start(&hadc3) != HAL_OK) {
      return false;
    }
    if (HAL_ADC_PollForConversion(&hadc3, ADC_POLL_TIMEOUT_MS) != HAL_OK) {
      HAL_ADC_Stop(&hadc3);
      return false;
    }
    sum += HAL_ADC_GetValue(&hadc3);
  }
  *raw_out = static_cast<float>(sum) / static_cast<float>(ADC_OVERSAMPLING);
  return true;
}

float RawToBar(float raw) {
  return (raw - g_cal_raw_0v) * P_MAX_BAR / (g_cal_raw_5v - g_cal_raw_0v);
}

void ResetAverage() {
  g_avg_count = 0;
  g_avg_index = 0;
}

void PushAverage(float raw) {
  g_avg_buf[g_avg_index] = raw;
  g_avg_index = (g_avg_index + 1) % PRESSURE_AVG_SIZE;
  if (g_avg_count < PRESSURE_AVG_SIZE) {
    g_avg_count++;
  }
  float sum = 0.0f;
  for (size_t i = 0; i < g_avg_count; ++i) {
    sum += g_avg_buf[i];
  }
  g_raw_avg      = sum / static_cast<float>(g_avg_count);
  g_pressure_bar = RawToBar(g_raw_avg);
}

bool AverageValid() {
  return g_avg_count >= PRESSURE_AVG_SIZE;
}

bool UsbTxReady() {
  if (hUsbDeviceHS.dev_state != USBD_STATE_CONFIGURED) {
    return false;
  }
  const auto *hcdc = static_cast<const USBD_CDC_HandleTypeDef *>(hUsbDeviceHS.pClassData);
  return hcdc != nullptr && hcdc->TxState == 0;
}

// Non-blocking: the message is dropped if USB is not connected or busy.
void Reply(const char *fmt, ...) {
  if (!UsbTxReady()) {
    g_tx_dropped++;
    return;
  }
  va_list args;
  va_start(args, fmt);
  const int len = vsnprintf(g_tx_buf, sizeof(g_tx_buf), fmt, args);
  va_end(args);
  if (len <= 0) {
    return;
  }
  const uint16_t n = (len < static_cast<int>(sizeof(g_tx_buf)))
                       ? static_cast<uint16_t>(len)
                       : static_cast<uint16_t>(sizeof(g_tx_buf) - 1);
  CDC_Transmit_HS(reinterpret_cast<uint8_t *>(g_tx_buf), n);
}

void StopRegulation() {
  SetValve(SAFE_POSITION_PCT);
  g_phase = Phase::Idle;
}

void RegulateStep(float pressure_bar) {
  const float phi       = g_rst.update(TARGET_PRESSURE_BAR, pressure_bar);
  const float angle_deg = prc::FlowToAngleDeg(phi);
  const float pct       = prc::AngleDegToPercentOpen(angle_deg);
  SetValve(pct);
}

void RunPhase() {
  switch (g_phase) {
    case Phase::Idle:
      break;

    case Phase::Priming:
      if (!AverageValid()) {
        break;
      }
      if (!prc::UpdateRstPolynomials(g_r, g_s, g_t, 0.0f)) {
        StopRegulation();
        Reply("ERR controller init failed, back to IDLE\r\n");
        break;
      }
      g_rst.reset(g_pressure_bar);
      SetValve(RAMP_BV_OPENING_PCT);
      g_phase = Phase::Ramp;
      break;

    case Phase::Ramp:
      if (g_pressure_bar >= RAMP_EXIT_BAR) {
        // Same as the REGULATE entry in prc_state.cpp: the controller
        // history restarts from the current pressure.
        g_rst.reset(g_pressure_bar);
        g_phase = Phase::Regulate;
        RegulateStep(g_pressure_bar);
      }
      break;

    case Phase::Regulate:
      RegulateStep(g_pressure_bar);
      break;
  }
}

// "cal0" / "cal5": store the current filtered raw value as the 0 V or 5 V
// calibration point (RAM only). IDLE only, so the regulation never sees the
// pressure scale change.
void HandleCalibration(bool at_5v) {
  const char *name = at_5v ? "cal5" : "cal0";
  if (g_phase != Phase::Idle) {
    Reply("ERR %s only in IDLE (%s)\r\n", name, PhaseName(g_phase));
    return;
  }
  if (!AverageValid()) {
    Reply("ERR %s pressure average not ready\r\n", name);
    return;
  }
  const float raw  = g_raw_avg;
  const float cal0 = at_5v ? g_cal_raw_0v : raw;
  const float cal5 = at_5v ? raw : g_cal_raw_5v;
  if (cal5 <= cal0) {
    Reply("ERR %s rejected, cal5=%.0f <= cal0=%.0f\r\n", name, cal5, cal0);
    return;
  }
  g_cal_raw_0v   = cal0;
  g_cal_raw_5v   = cal5;
  g_pressure_bar = RawToBar(g_raw_avg);
  Reply("OK %s raw=%.0f\r\n", name, raw);
}

void HandleCommand() {
  if (!g_cmd_ready) {
    return;
  }
  char cmd[sizeof(g_cmd)];
  __DMB();
  std::memcpy(cmd, g_cmd, sizeof(cmd));
  __DMB();
  g_cmd_ready = false;

  // Trim and lower-case.
  char *start = cmd;
  while (*start == ' ' || *start == '\t') start++;
  char *end = start + std::strlen(start);
  while (end > start && (end[-1] == ' ' || end[-1] == '\t')) *--end = '\0';
  for (char *c = start; *c; ++c) *c = static_cast<char>(std::tolower(static_cast<unsigned char>(*c)));

  if (std::strcmp(start, "start") == 0) {
    if (g_phase != Phase::Idle) {
      Reply("ERR already running (%s)\r\n", PhaseName(g_phase));
      return;
    }
    ResetAverage();
    g_overruns    = 0;
    g_max_iter_us = 0;
    g_phase = Phase::Priming;
    Reply("OK start, setpoint %.2f bar\r\n", TARGET_PRESSURE_BAR);
  } else if (std::strcmp(start, "stop") == 0) {
    StopRegulation();
    Reply("OK stop, valve at %.1f %%\r\n", g_applied_pct);
  } else if (std::strcmp(start, "status") == 0) {
    Reply("phase=%s p=%.2f bar raw=%.0f sp=%.2f bar valve=%.1f %% "
          "overruns=%lu max_us=%lu adc_err=%lu cal0=%.0f cal5=%.0f\r\n",
          PhaseName(g_phase), g_pressure_bar, g_raw_avg, TARGET_PRESSURE_BAR,
          g_applied_pct, (unsigned long)g_overruns, (unsigned long)g_max_iter_us,
          (unsigned long)g_adc_errors, g_cal_raw_0v, g_cal_raw_5v);
  } else if (std::strcmp(start, "cal0") == 0 || std::strcmp(start, "cal5") == 0) {
    HandleCalibration(start[3] == '5');
  } else {
    Reply("ERR unknown command, use: start | stop | status | cal0 | cal5\r\n");
  }
}

} // namespace

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

void bench_init(void) {
  EnableCycleCounter();

  BallValve().setCallback(&OnValveChange);
  SetValve(SAFE_POSITION_PCT);

  if (!ConfigurePressureAdc()) {
    g_adc_errors++;
  }

  g_phase   = Phase::Idle;
  g_next_ms = HAL_GetTick() + PERIOD_MS;
}

void bench_tick(void) {
  const uint32_t now = HAL_GetTick();
  if (static_cast<int32_t>(now - g_next_ms) < 0) {
    return;
  }
  if (now - g_next_ms >= PERIOD_MS) {
    // At least one full period late: count it and resync, without running
    // several controller updates back to back.
    g_overruns++;
    g_next_ms = now + PERIOD_MS;
  } else {
    g_next_ms += PERIOD_MS;
  }

  const uint32_t t0 = DWT->CYCCNT;

  float raw = 0.0f;
  if (ReadPressureRaw(&raw)) {
    PushAverage(raw);
    RunPhase();
  } else {
    // Keep the last valve command, skip this controller step.
    g_adc_errors++;
  }

  // After the valve command, so a reply never delays it.
  HandleCommand();

  const uint32_t cycles_per_us = SystemCoreClock / 1000000U;
  const uint32_t iter_us = (DWT->CYCCNT - t0) / cycles_per_us;
  if (iter_us > g_max_iter_us) {
    g_max_iter_us = iter_us;
  }
}

void bench_usb_rx(const uint8_t *buf, uint32_t len) {
  for (uint32_t i = 0; i < len; ++i) {
    const char c = static_cast<char>(buf[i]);
    if (c == '\r' || c == '\n') {
      // A new command is ignored while the previous one is still pending.
      if (g_rx_len > 0 && !g_cmd_ready) {
        std::memcpy(g_cmd, g_rx_line, g_rx_len);
        g_cmd[g_rx_len] = '\0';
        __DMB();
        g_cmd_ready = true;
      }
      g_rx_len = 0;
    } else if (g_rx_len < sizeof(g_rx_line) - 1) {
      g_rx_line[g_rx_len++] = c;
    }
  }
}
