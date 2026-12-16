#pragma once

// Bench (HIL) pressure regulation for a single ETH ball valve.
//
// Replaces main_init()/main_tick()/Prc_Fsm_Tick() when BENCH_REGULATION is
// set in Core/Src/main.c: no FSM, no CAN, no I2C sensors, no SD logging.
// Tank pressure is read on an analog input (0-5 V bench signal through a
// divider), the ball valve is driven by the existing RST controller, and
// the test is started/stopped with text commands over USB CDC.

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Call once after the CubeMX peripheral init (needs TIM4, ADC3, USB).
void bench_init(void);

// Call from the super-loop as often as possible. Runs one regulation step
// every 10 ms (absolute deadline) and returns immediately otherwise.
void bench_tick(void);

// Called from CDC_Receive_HS() (USB interrupt context). Only buffers the
// bytes; commands are parsed in bench_tick().
void bench_usb_rx(const uint8_t *buf, uint32_t len);

#ifdef __cplusplus
}
#endif
