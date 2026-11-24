/*
 * ----------------------------------------------------------------------
 *
 * File: pwr.c
 *
 * Last edited: 30.10.2025
 *
 * Copyright (c) 2024 ETH Zurich and University of Bologna
 *
 * Authors:
 * - Philipp Schilk (schilkp@ethz.ch), ETH Zurich
 * - Philip Wiese (wiesep@iis.ee.ethz.ch), ETH Zurich
 *
 * ----------------------------------------------------------------------
 * SPDX-License-Identifier: Apache-2.0
 *
 * Licensed under the Apache License, Version 2.0 (the License); you may
 * not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an AS IS BASIS, WITHOUT
 * WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * M8: CUT DOWN FROM SENSEI-SDK NRF/SYSTEM/PWR/PWR.C (@ D8F4662).
 *  - NO max77654_reset() BEFORE max77654_init(). THE RESET IS A SOFTWARE COLD
 *    RESET: IT SWITCHES ALL RAILS OFF AND BACK ON. ON THE SENSEI BOARD THE NRF
 *    HAS ITS OWN SUPPLY. ON THIS BOARD IT RUNS FROM SBB1 (DVDD_3.3), SO THE
 *    RESET WOULD RESTART THE NRF, WHICH WOULD RESET THE PMIC AGAIN: BOOT LOOP.
 *  - NO GAP9 AND LED GPIOS, NO pwr_bsp_init() (BIOGAP: GAP9 AND SOFT-RESET
 *    PINS ONLY), NO thread_pwr (BATTERY PERCENT COMES LATER), NO pwr_start()
 *    AND pwr_kill().
 *  - NEW: PMIC_IRQ INTERRUPT -> WORK ITEM THAT READS AND LOGS THE FLAGS.
 *  - NEW: pwr_bat_mV() MEASURES DIRECTLY INSTEAD OF READING thread_pwr'S VALUE.
 */

#include "pwr.h"

#include "bsp/pmic_bsp.h"
#include "config/pmic_default.h"
#include "pwr/pwr_common.h"

#include "max77654.h"
#include "max77654_reg.h"

#include <string.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

// ======== Defines/Variables ======================================================================

LOG_MODULE_REGISTER(pwr);

static const struct device *pwr_i2c = DEVICE_DT_GET(DT_ALIAS(i2ca));

/* M8: nIRQ OF THE PMIC (OPEN DRAIN, R34 PULL-UP). P0.05 IN THE OVERLAY. */
static const struct gpio_dt_spec pmic_irq_gpio = GPIO_DT_SPEC_GET(DT_NODELABEL(pmic_irq), gpios);
static struct gpio_callback pmic_irq_cb;

// PWR mutex:
// Has to be held to operate on the power subsys. For the public pwr interface this is managed automatically.
K_MUTEX_DEFINE(pwr_mutex);

// Driver handle:
struct max77654_h pmic_h = {
    .read_regs = pmic_bsp_read_regs,
    .write_regs = pmic_bsp_write_regs,
    .adc_read = pmic_bsp_adc_read,
    .log = pmic_bsp_log,
    .conf = PMIC_CONFIG_DEFAULT,
};

atomic_t pwr_is_initialised = ATOMIC_INIT(0);

// ======== Interrupt ==============================================================================

/* M8: THE INTERRUPT ONLY SCHEDULES WORK. I2C MUST NOT RUN IN INTERRUPT
 * CONTEXT, SAME IDEA AS data_rdy_gpio_cb() AND ppg_intb_isr(). */
static void pmic_irq_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	struct max77654_int flags = {0};
	max77654_err_t err;

	if (k_mutex_lock(&pwr_mutex, PWR_MUTEX_TIMEOUT) < 0) {
		LOG_WRN("PMIC IRQ: mutex timeout");
		return;
	}
	/* READING THE INTERRUPT REGISTERS CLEARS THEM AND RELEASES nIRQ. */
	err = max77654_get_int_flags(&pmic_h, &flags);
	k_mutex_unlock(&pwr_mutex);

	if (err != E_MAX77654_SUCCESS) {
		LOG_ERR("PMIC IRQ: reading flags failed");
		return;
	}

	LOG_INF("PMIC IRQ: nEN_f=%d chgin=%d chgin_ctrl=%d chg=%d thm=%d tj_reg=%d sys_ctrl=%d",
		flags.nen_f, flags.chgin, flags.chgin_ctrl, flags.chg, flags.thm, flags.tj_reg,
		flags.sys_ctrl);
	pwr_log_status();
}

static K_WORK_DEFINE(pmic_irq_work, pmic_irq_work_fn);

static void pmic_irq_isr(const struct device *dev, struct gpio_callback *cb, uint32_t pins)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(cb);
	ARG_UNUSED(pins);
	k_work_submit(&pmic_irq_work);
}

static int pmic_irq_init(void)
{
	if (!gpio_is_ready_dt(&pmic_irq_gpio)) {
		LOG_ERR("PMIC_IRQ GPIO not ready");
		return -1;
	}
	if (gpio_pin_configure_dt(&pmic_irq_gpio, GPIO_INPUT) < 0) {
		LOG_ERR("PMIC_IRQ GPIO init error");
		return -1;
	}
	gpio_init_callback(&pmic_irq_cb, pmic_irq_isr, BIT(pmic_irq_gpio.pin));
	gpio_add_callback(pmic_irq_gpio.port, &pmic_irq_cb);
	if (gpio_pin_interrupt_configure_dt(&pmic_irq_gpio, GPIO_INT_EDGE_TO_ACTIVE) < 0) {
		LOG_ERR("PMIC_IRQ interrupt config error");
		return -1;
	}
	return 0;
}

// ======== Safe start ============================================================================

/*
 * BRING-UP (23.11.2026): THE FIRST FIRMWARE WROTE THE WHOLE PMIC CONFIGURATION AT
 * ONCE (max77654_init()): SBB1 1.8 -> 3.3 V AND SBB2 0 -> 4.0 V AT THE SAME TIME,
 * BOTH WITH 0.5 A PEAK CURRENT. ON THE OWN BOARD THE PMIC THEN SHUT DOWN WITHIN
 * MILLISECONDS AFTER EVERY BOOT (nRST LOW, DVDD BACK AT THE OTP 1.8 V), AND THE
 * DEBUGGER NO LONGER GOT A WINDOW TO CONNECT. THIS START AVOIDS BOTH:
 *  1. WAIT CONFIG_APP_PMIC_START_DELAY_MS BEFORE THE FIRST PMIC WRITE. THE PMIC
 *     IS STILL IN ITS OTP STATE THEN, SO A DEBUGGER CAN ALWAYS CONNECT AND
 *     REFLASH, WHATEVER GOES WRONG LATER.
 *  2. READ AND PRINT ERCFLAG FIRST: WHY THE PMIC LAST RESET OR SWITCHED OFF.
 *  3. CHANGE ONE THING AT A TIME, WITH A MARKER BEFORE EACH STEP. THE LAST
 *     MARKER IN THE RTT LOG SHOWS WHICH STEP THE PMIC DID NOT SURVIVE.
 *     printk() GOES STRAIGHT TO RTT, LOG_*() IS DEFERRED AND CAN BE LOST.
 *  4. SBB1 IS RAISED IN 100 MV STEPS INSTEAD OF ONE 1.5 V JUMP. SBB2 (V_LED)
 *     IS SWITCHED ON ONLY AFTERWARDS, AND CAN BE LEFT OFF (CONFIG_APP_PMIC_VLED).
 */

#define PWR_OTP_SBB1_MV 1800U /* MAX77654B OTP: SBB1 STARTS AT 1.8 V, FORCED ON */
#define PWR_SBB_MIN_MV 800U   /* LOWEST SBB OUTPUT VOLTAGE (DATASHEET, 50 MV STEPS) */

static void pwr_stage(const char *msg)
{
  printk("PMIC STAGE: %s\n", msg);
  k_msleep(20); /* GIVE RTT TIME TO SHIP THE LINE BEFORE THE NEXT STEP */
}

/* READ WHAT THE PMIC IS DOING NOW. AFTER A COLD START THIS IS THE OTP STATE
 * (SBB1 1.8 V ON, SBB2 OFF). AFTER A WARM RESET OF THE NRF (FLASH, RESET BUTTON,
 * CRASH) THE PMIC KEEPS RUNNING WITH THE LAST FIRMWARE'S VALUES (E.G. 3.3 V AND
 * 4.0 V). STARTING FROM THE OTP VALUES THEN WOULD PULL DVDD DOWN TO 1.8 V AND
 * SWITCH V_LED OFF, ONLY TO RAMP THEM UP AGAIN (SEEN ON THE SCOPE 24.11.2026). */
static int pwr_read_sbb(uint8_t reg_a, uint8_t reg_b, uint32_t *mV, bool *on)
{
  uint8_t a = 0, b = 0;
  if (pmic_h.read_regs(reg_a, 1, &a) != E_MAX77654_SUCCESS ||
      pmic_h.read_regs(reg_b, 1, &b) != E_MAX77654_SUCCESS) {
    return -1;
  }
  *mV = PWR_SBB_MIN_MV + 50U * (a & MAX77654__REG_CNFG_SBB1_A__FIELD_TV_SBB);
  *on = (b & MAX77654__REG_CNFG_SBB1_B__FIELD_EN_SBB) == MAX77654_REG_ON;
  return 0;
}

/* MOVE ONE SBB FROM from_mV TO to_mV IN 100 MV STEPS, 2 MS APART. */
static __maybe_unused int pwr_ramp_sbb(max77654_sbb_t sbb, uint32_t from_mV, uint32_t to_mV)
{
  uint32_t mV = from_mV;
  while (mV != to_mV) {
    if (to_mV > mV) {
      mV = (to_mV - mV > 100U) ? mV + 100U : to_mV;
    } else {
      mV = (mV - to_mV > 100U) ? mV - 100U : to_mV;
    }
    pmic_h.conf.sbb_conf[sbb].output_voltage_mV = mV;
    if (max77654_config_sbb(&pmic_h, sbb) != E_MAX77654_SUCCESS) {
      LOG_ERR("SBB%d step to %u mV failed", (int)sbb, mV);
      return -1;
    }
    k_msleep(2);
  }
  return 0;
}

static int pwr_safe_start(void)
{
  /* KEEP THE TARGET VALUES, START FROM A CONFIGURATION THAT CHANGES NO RAIL. */
  const uint32_t sbb1_target_mV = pmic_h.conf.sbb_conf[1].output_voltage_mV;
  const uint32_t sbb2_target_mV = pmic_h.conf.sbb_conf[2].output_voltage_mV;
  const max77654_en_t sbb2_target_en = pmic_h.conf.sbb_conf[2].en;

  printk("PMIC: waiting %d ms before the first PMIC write (debugger window)\n",
         CONFIG_APP_PMIC_START_DELAY_MS);
  k_msleep(CONFIG_APP_PMIC_START_DELAY_MS);

  /* 1. ERCFLAG BEFORE ANY WRITE. READING CLEARS IT. A FAILED READ MEANS NO PMIC
   *    (THE DK) OR AN I2C PROBLEM: THEN NOTHING IS WRITTEN AT ALL. */
  struct max77654_erc erc = {0};
  if (max77654_get_erc_flags(&pmic_h, &erc) != E_MAX77654_SUCCESS) {
    LOG_ERR("PMIC not reachable on I2C, nothing written");
    return -1;
  }
  printk("PMIC last event: wdt_rst=%d wdt_off=%d sft_crst=%d sft_off=%d mrst=%d "
         "sysuvlo=%d sysovlo=%d tovld=%d\n",
         erc.wdt_rst, erc.wdt_off, erc.sft_crst_f, erc.sft_off_f, erc.mrst, erc.sysuvlo,
         erc.sysovlo, erc.tovld);

  /* 2. WHERE THE RAILS ARE NOW (COLD START: OTP, WARM RESET: LAST FIRMWARE). */
  uint32_t sbb1_now_mV = PWR_OTP_SBB1_MV, sbb2_now_mV = PWR_SBB_MIN_MV;
  bool sbb1_on = true, sbb2_on = false;
  if (pwr_read_sbb(MAX77654__REG_CNFG_SBB1_A, MAX77654__REG_CNFG_SBB1_B, &sbb1_now_mV, &sbb1_on) != 0 ||
      pwr_read_sbb(MAX77654__REG_CNFG_SBB2_A, MAX77654__REG_CNFG_SBB2_B, &sbb2_now_mV, &sbb2_on) != 0) {
    LOG_ERR("reading the SBB settings failed, nothing written");
    return -1;
  }
  printk("PMIC now: SBB1 %u mV, SBB2 %s %u mV\n", sbb1_now_mV, sbb2_on ? "on" : "off", sbb2_now_mV);

  /* 3. EVERYTHING EXCEPT THE RAILS: CID CHECK, GLOBAL, CHARGER, SBB0/LDOS OFF,
   *    INTERRUPTS, GPIOS. SBB1 AND SBB2 ARE WRITTEN WITH THEIR CURRENT STATE,
   *    SO NO RAIL MOVES HERE. */
  pmic_h.conf.sbb_conf[1].output_voltage_mV = sbb1_now_mV;
  pmic_h.conf.sbb_conf[2].output_voltage_mV = sbb2_now_mV;
  pmic_h.conf.sbb_conf[2].en = sbb2_on ? MAX77654_REG_ON : MAX77654_REG_OFF;
  pwr_stage("1 config without rail changes");
  if (max77654_init(&pmic_h) != E_MAX77654_SUCCESS) {
    LOG_ERR("Driver init failed.");
    return -1;
  }
  pwr_stage("1 done");

  /* 4. DVDD: CURRENT VALUE -> TARGET IN 100 MV STEPS. */
#if defined(CONFIG_APP_PMIC_RAISE_DVDD)
  pwr_stage("2 move DVDD (SBB1) to target");
  if (pwr_ramp_sbb(MAX77654_SBB1, sbb1_now_mV, sbb1_target_mV) != 0) {
    return -1;
  }
  pwr_stage("2 done, DVDD at target");
#else
  ARG_UNUSED(sbb1_target_mV);
  pwr_stage("2 skipped, DVDD stays where it is (CONFIG_APP_PMIC_RAISE_DVDD=n)");
#endif

  /* 5. V_LED (SBB2) LAST, ON ITS OWN. A SINGLE 1.8 -> 3.3 V JUMP ON SBB1 PULLED
   *    V_SYS BELOW UVLO, 100 MV STEPS ONLY DIP IT BY ~0.25 V (24.11.2026). SO SBB2
   *    IS SWITCHED ON AT ITS LOWEST VOLTAGE AND RAISED IN THE SAME STEPS. */
#if defined(CONFIG_APP_PMIC_VLED)
  if (!sbb2_on) {
    pwr_stage("3 switch on V_LED (SBB2) at its minimum");
    sbb2_now_mV = PWR_SBB_MIN_MV;
    pmic_h.conf.sbb_conf[2].output_voltage_mV = sbb2_now_mV;
    pmic_h.conf.sbb_conf[2].en = sbb2_target_en;
    if (max77654_config_sbb(&pmic_h, MAX77654_SBB2) != E_MAX77654_SUCCESS) {
      LOG_ERR("SBB2 config failed");
      return -1;
    }
    k_msleep(2);
  }
  pwr_stage("3 move V_LED to target");
  if (pwr_ramp_sbb(MAX77654_SBB2, sbb2_now_mV, sbb2_target_mV) != 0) {
    return -1;
  }
  pwr_stage("3 done, V_LED on");
#else
  ARG_UNUSED(sbb2_target_mV);
  ARG_UNUSED(sbb2_target_en);
  pwr_stage("3 skipped, V_LED unchanged (CONFIG_APP_PMIC_VLED=n)");
#endif

  LOG_INF("driver init OK.");
  return 0;
}

// ======== Functions ==============================================================================

int pwr_init() {

  if (!device_is_ready(pwr_i2c)) {
    LOG_ERR("I2C device %s is not ready\n", pwr_i2c->name);
    return -1;
  }

  int err = 0;

  if (k_mutex_lock(&pwr_mutex, PWR_MUTEX_TIMEOUT) < 0) {
    LOG_ERR("PWR Deadlock!");
    return -1;
  }

  /* M8: NO max77654_reset() HERE, SEE THE TOP OF THIS FILE. */

  /* BRING-UP: SAFE, STAGED START. SEE pwr_safe_start() ABOVE. */
  if (pwr_safe_start() != 0) {
    err = -1;
    goto cleanup;
  }

  /* M8: CLEAR OLD INTERRUPT FLAGS BEFORE ARMING, SO nIRQ IS HIGH. */
  struct max77654_int flags;
  (void)max77654_get_int_flags(&pmic_h, &flags);

  if (pmic_irq_init() < 0) {
    err = -1;
    goto cleanup;
  }

  atomic_set(&pwr_is_initialised, true);

cleanup:
  k_mutex_unlock(&pwr_mutex);
  return err;
}

uint32_t pwr_bat_mV() {
  uint32_t mV = 0;

  /* M8: MEASURED HERE, SENSEI READS A VALUE THAT thread_pwr UPDATES. */
  if (!atomic_get(&pwr_is_initialised)) {
    return 0;
  }
  if (k_mutex_lock(&pwr_mutex, PWR_MUTEX_TIMEOUT) < 0) {
    return 0;
  }
  if (max77654_measure(&pmic_h, MAX77654_BATT_V, &mV) != E_MAX77654_SUCCESS) {
    mV = 0;
  }
  k_mutex_unlock(&pwr_mutex);
  return mV;
}

void pwr_log_status(void)
{
	struct max77654_stat stat = {0};
	uint32_t bat_mV = 0, sys_mV = 0;
	max77654_err_t err = E_MAX77654_SUCCESS;

	if (!atomic_get(&pwr_is_initialised)) {
		return;
	}
	if (k_mutex_lock(&pwr_mutex, PWR_MUTEX_TIMEOUT) < 0) {
		return;
	}
	err |= max77654_get_stat(&pmic_h, &stat);
	err |= max77654_measure(&pmic_h, MAX77654_BATT_V, &bat_mV);
	err |= max77654_measure(&pmic_h, MAX77654_VSYS, &sys_mV);
	k_mutex_unlock(&pwr_mutex);

	if (err != E_MAX77654_SUCCESS) {
		LOG_WRN("PMIC status read failed");
		return;
	}

	/* CHG_DTLS: 0 OFF, 1 PREQUAL, 2 CC, 4 CV, 6 TOP-OFF, 8 DONE, 0xA-0xC FAULT.
	 * CHGIN_DTLS: 0 UVLO (NO USB), 3 OK. THM_DTLS: 0 OFF, 5 OK. */
	LOG_INF("PMIC: bat=%u mV sys=%u mV charging=%d chg=%d chgin=%d thm=%d", bat_mV, sys_mV,
		stat.charging_active, stat.charger_status, stat.chgin_status,
		stat.thermistor_status);
}
