// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef OPD2515_PMIC_IRQ_H
#define OPD2515_PMIC_IRQ_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define OPD_PMIC_INTID (32u + 746u)   // PDC pin 1 of the live device tree (qcom,pdc-ranges 0 -> SPI 745)
#define OPD_COVER_INTID (32u + 723u)  // PDC pin 136 (qcom,pdc-ranges 130 -> SPI 717) = TLMM GPIO 88
#define OPD_PLUG_INTID (32u + 726u)   // PDC pin 139 of the same range = TLMM GPIO 61, the charge pump's interrupt
#define OPD_TAP_INTID (32u + 506u)    // PDC pin 182 (qcom,pdc-ranges 180 -> SPI 504) = TLMM GPIO 55, the touch controller's interrupt
enum {OpdPmicNone = 0, OpdPmicPowerKey = 1, OpdPmicAlarm = 3, OpdPmicCover = 4, OpdPmicPlug = 5, OpdPmicTap = 7};   // 2 and 6: Opd2515Sleep.cpp
void opd2515_pmic_irq_init(uint32_t volDownPpid, void (*keyDown)(void));   // keyDown: primary interrupt context. Nothing without platform-sleep=1
int  opd2515_pmic_keys_armed(void);             // every one of the three keys raises an interrupt when it goes down
int  opd2515_pmic_irq_armed(void);              // the power key raises an interrupt
int  opd2515_pmic_irq_should_wake(void);        // asleep, boot core alone: OpdPmic...
int  opd2515_cover_set(int on);                  // opening the cover ends a sleep; 1 = that works now
int  opd2515_cover_should_wake(void);           // asleep, boot core alone: OpdPmicCover when the cover is open
int  opd2515_plug_wake_set(int on);              // a charger being plugged in ends a sleep; 1 = that works now
int  opd2515_plug_should_wake(void);            // asleep, boot core alone: OpdPmicPlug
int  opd2515_plug_or_cover_pending(void);        // last core before sleep: an edge may have been handled already
// A low line requests a gesture frame check. fell may run during arm or in primary interrupt context.
// 1 = armed, 0 = off (including a clean arm failure). A negative result
// from either operation requires another disarm before the controller resets.
int  opd2515_tap_set(int on, void (*fell)(void));
int  opd2515_tap_cleanup_pending(void);        // last core: route owned but not usable, keep the system out of PSCI
int  opd2515_tap_read_pending(void);           // last core: GEST read or delivery in progress, even after disarm
int  opd2515_tap_level(void);                  // GPIO55: -1 unavailable, 0 asserted, 1 released
int  opd2515_tap_line_low(void);
void opd2515_tap_sleep_snapshot(int after);    // last core, MMIO reads only
void opd2515_tap_resume_pulse(void);           // thread context after a dark wake
// Pair read_begin with read_end on success or finish_recheck after a failed
// drain has disarmed, delivered any final tap and published completion.
void opd2515_tap_read_begin(void);
int  opd2515_tap_take_resume(void);            // reader only: after tap_set(0), take one latched resume even if disarm failed
void opd2515_tap_finish_recheck(void);
void opd2515_tap_read_end(void);
int  opd2515_tap_should_wake(void);             // asleep, boot core alone: OpdPmicTap
int  opd2515_pmic_battery(int32_t raw[3], uint32_t *microvolts);   // the gauge's last currents, about 1 mA each, > 0 out of the battery; also asleep
int  opd2515_pmic_alarm(uint32_t seconds);      // the PMIC's clock alarm in so many seconds, 0 = off
#ifdef __cplusplus
}
#endif
#endif
