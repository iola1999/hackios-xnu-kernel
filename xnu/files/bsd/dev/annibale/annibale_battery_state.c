/*
 * The battery state the kernel publishes. A battery driver hands its readings to
 * annibale_battery_report(), which keeps the state for the kern.annibale.battery_* sysctls
 * and passes it on to iokit/Kernel/AnnibaleBattery.cpp.
 */
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <sys/annibale_input.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

static int battery_soc_percent = -1, battery_voltage_mv = -1, battery_current_ma;
static int battery_temperature_c = -273, battery_present, battery_charger_present;
static int battery_charging, battery_soc_estimated, battery_charger_action = -1;

/* for others in the kernel (the flashlight's thermal guard): -273 while it is not known */
int
annibale_battery_temperature(void)
{
	return battery_temperature_c;
}

int
annibale_battery_external(void)
{
	return battery_charger_present;
}

SYSCTL_NODE(_kern, OID_AUTO, annibale, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "annibale phone bits");
SYSCTL_INT(_kern_annibale, OID_AUTO, battery_soc, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_soc_percent, 0, "battery state of charge, 0..100 percent, or -1 if unknown");
SYSCTL_INT(_kern_annibale, OID_AUTO, battery_voltage_mv, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_voltage_mv, 0, "battery voltage in millivolts, or -1 if unknown");
SYSCTL_INT(_kern_annibale, OID_AUTO, battery_current_ma, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_current_ma, 0, "gauge current in milliamps");
SYSCTL_INT(_kern_annibale, OID_AUTO, battery_temperature_c, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_temperature_c, 0, "BQ27Z561 temperature rounded to degrees Celsius");
SYSCTL_INT(_kern_annibale, OID_AUTO, battery_present, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_present, 0, "1 if a battery sample is available");
SYSCTL_INT(_kern_annibale, OID_AUTO, battery_charger_present, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charger_present, 0, "1 when an external supply is detected");
SYSCTL_INT(_kern_annibale, OID_AUTO, battery_charging, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charging, 0, "1 while an attached charger is charging a non-full battery");
SYSCTL_INT(_kern_annibale, OID_AUTO, battery_soc_estimated, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_soc_estimated, 0, "1 only when SOC had to be estimated from voltage");
SYSCTL_INT(_kern_annibale, OID_AUTO, battery_charger_action, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charger_action, 0, "last Qualcomm charger action, for diagnostics");

/* Optional gauge words retain their last measured values across a partial read. */
static int battery_charge_uah, battery_full_uah, battery_design_uah, battery_cycles;

SYSCTL_INT(_kern_annibale, OID_AUTO, battery_charge_uah, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charge_uah, 0, "what the battery holds by its fuel gauge, in uAh (0 if unknown)");
SYSCTL_INT(_kern_annibale, OID_AUTO, battery_full_uah, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_full_uah, 0, "the battery's full charge as the fuel gauge has learnt it, in uAh (0 if unknown)");
SYSCTL_INT(_kern_annibale, OID_AUTO, battery_design_uah, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_design_uah, 0, "the battery's charge as designed, in uAh (0 if unknown)");
SYSCTL_INT(_kern_annibale, OID_AUTO, battery_cycles, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_cycles, 0, "the battery's charge cycles (0 if unknown)");
SYSCTL_INT(_kern_annibale, OID_AUTO, battery_from_dsp, CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, "legacy battery source flag; gauge readings are collected on the application processor");

/* A test: the kernel and iOS take the cable for pulled, with a computer still on it. The host's commands wait meanwhile. */
static int battery_unplugged;
SYSCTL_INT(_kern_annibale, OID_AUTO, battery_unplugged, CTLFLAG_RW | CTLFLAG_LOCKED,
    &battery_unplugged, 0, "1: report no external supply from the next sample on, whatever is on the port");

extern void AnnibaleBatteryReport(const void *state, unsigned size);     /* iokit/Kernel/AnnibaleBattery.cpp */

void
annibale_battery_report(const struct annibale_battery_state *b)
{
	int percent = (b->percent_hundredths + 50) / 100;
	struct annibale_battery_state unplugged;

	if (battery_unplugged != 0) {
		unplugged = *b;
		unplugged.external = 0;
		unplugged.status = 2;           /* POWER_SUPPLY_STATUS_DISCHARGING */
		b = &unplugged;
	}

	battery_soc_percent = percent < 0 ? 0 : percent > 100 ? 100 : percent;
	battery_voltage_mv = b->voltage_uv / 1000;
	battery_current_ma = b->current_ua / 1000;
	battery_temperature_c = (b->temperature_hundredths + (b->temperature_hundredths < 0 ? -50 : 50)) / 100;
	battery_present = b->present != 0;
	battery_charger_present = b->external != 0;
	battery_charging = b->status == 1;      /* POWER_SUPPLY_STATUS_CHARGING */
	battery_soc_estimated = 0;
	battery_charger_action = b->status;
	if (b->charge_uah > 0) {
		battery_charge_uah = b->charge_uah;
	}
	if (b->full_uah > 0) {
		battery_full_uah = b->full_uah;
	}
	if (b->design_uah > 0) {
		battery_design_uah = b->design_uah;
	}
	if (b->cycles > 0) {
		battery_cycles = b->cycles;
	}
	AnnibaleBatteryReport(b, sizeof(*b));
}
