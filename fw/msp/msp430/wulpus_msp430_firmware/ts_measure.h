/*
 * TS_MEASURE.H  –  TEST CODE, NOT PART OF WULPUS.
 *
 * MEASURES THE TIME FROM THE START OF THE ACQUISITION SEQUENCER
 * (SAPH_AASQTRIG = ASQTRIG IN triggerAcqTimerFastEvent()) TO THE RISING
 * EDGE OF DATA_READY (usWaitForSpiDmaRx()), WITH TIMER TA3 (UNUSED BY WULPUS).
 *
 * TA3: SMCLK / 8, CONTINUOUS MODE. WITH SMCLK = 8 MHZ: 1 TICK = 1 US,
 * RANGE 65.5 MS. CHECK ts_smclk_hz IN CCS; IF IT IS NOT 8000000:
 *     US = TICKS * 8 * 1e6 / ts_smclk_hz
 *
 * READ IN CCS (EXPRESSIONS WINDOW, AFTER PAUSING):
 *     ts_last, ts_min, ts_max, ts_sum, ts_count, ts_smclk_hz
 *     MEAN = ts_sum / ts_count
 *
 * PULSE TIME RELATIVE TO DATA_READY:
 *     t_pulse = t_DATA_READY - ts_mean + start_ppg   (start_ppg FROM BIOGUI)
 *
 * TO REMOVE: SET TS_MEASURE TO 0 (ALL HOOKS BECOME EMPTY), OR DELETE THE
 * FILE AND THE LINES MARKED "TS_MEASURE" IN main.c, uslib.c AND us_spi.c.
 */

#ifndef TS_MEASURE_H_
#define TS_MEASURE_H_

#define TS_MEASURE 1

#if TS_MEASURE

#include <msp430.h>
#include <stdint.h>
#include <stdbool.h>

/* DEFINED ONCE IN main.c */
extern volatile uint16_t ts_t0;
extern volatile bool     ts_armed;
extern volatile uint16_t ts_last;
extern volatile uint16_t ts_min;
extern volatile uint16_t ts_max;
extern volatile uint32_t ts_sum;
extern volatile uint32_t ts_count;
extern volatile uint32_t ts_smclk_hz;

/* START TA3 FROM SMCLK / 8 IN CONTINUOUS MODE */
static inline void tsMeasureInit(void)
{
    TA3CTL   = TASSEL__SMCLK | ID__8 | MC__CONTINUOUS | TACLR;
    TA3EX0   = TAIDEX_0;
    ts_armed = false;
    ts_min   = 0xFFFF;
    ts_max   = 0;
    ts_sum   = 0;
    ts_count = 0;
}

/* CALL DIRECTLY BEFORE SAPH_AASQTRIG = ASQTRIG */
static inline void tsMeasureStart(void)
{
    ts_t0    = TA3R;
    ts_armed = true;
}

/* CALL DIRECTLY BEFORE DATA_READY GOES HIGH. ONLY COUNTS IF A START CAME
 * BEFORE (usWaitForSpiDmaRx() IS ALSO USED WITHOUT A MEASUREMENT). */
static inline void tsMeasureStop(void)
{
    if (!ts_armed) {
        return;
    }
    uint16_t d = (uint16_t)(TA3R - ts_t0);   /* WRAP-SAFE */
    ts_armed = false;
    ts_last  = d;
    if (d < ts_min) { ts_min = d; }
    if (d > ts_max) { ts_max = d; }
    ts_sum  += d;
    ts_count++;
}

#else

#define tsMeasureInit()  do { } while (0)
#define tsMeasureStart() do { } while (0)
#define tsMeasureStop()  do { } while (0)

#endif /* TS_MEASURE */

#endif /* TS_MEASURE_H_ */
