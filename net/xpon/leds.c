// SPDX-License-Identifier: GPL-2.0-only
/* Standard PON / LOS / Fiber LED indicators driven by net/xpon state. */

#include <linux/err.h>
#include <linux/leds.h>
#include <linux/of.h>
#include <linux/property.h>

#include "internal.h"

#if IS_REACHABLE(CONFIG_LEDS_CLASS)

enum {
	XPON_LED_OFF = 0,
	XPON_LED_ON,
	XPON_LED_BLINK,
};

static struct led_classdev *xpon_led_get_by_name(struct xpon_device *xpon,
						 const char *name)
{
	struct led_classdev *led;

	if (!xpon->class_dev)
		return NULL;

	led = led_get(xpon->class_dev, (char *)name);
	if (IS_ERR(led))
		return NULL;

	return led;
}

void xpon_leds_try_bind(struct xpon_device *xpon)
{
	if (!xpon->class_dev)
		return;

	if (!xpon->pon_led) {
		xpon->pon_led = xpon_led_get_by_name(xpon, "pon");
		if (xpon->pon_led)
			xpon->pon_led_owned = true;
	}
	if (!xpon->los_led) {
		xpon->los_led = xpon_led_get_by_name(xpon, "los");
		if (xpon->los_led)
			xpon->los_led_owned = true;
	}
	if (!xpon->fiber_led) {
		xpon->fiber_led = xpon_led_get_by_name(xpon, "fiber");
		if (xpon->fiber_led)
			xpon->fiber_led_owned = true;
	}
}

void xpon_leds_cleanup(struct xpon_device *xpon)
{
	if (xpon->pon_led) {
		led_set_brightness(xpon->pon_led, LED_OFF);
		if (xpon->pon_led_owned)
			led_put(xpon->pon_led);
		xpon->pon_led = NULL;
		xpon->pon_led_owned = false;
	}
	if (xpon->los_led) {
		led_set_brightness(xpon->los_led, LED_OFF);
		if (xpon->los_led_owned)
			led_put(xpon->los_led);
		xpon->los_led = NULL;
		xpon->los_led_owned = false;
	}
	if (xpon->fiber_led) {
		led_set_brightness(xpon->fiber_led, LED_OFF);
		if (xpon->fiber_led_owned)
			led_put(xpon->fiber_led);
		xpon->fiber_led = NULL;
		xpon->fiber_led_owned = false;
	}
	xpon->pon_led_mode = XPON_LED_OFF;
	xpon->los_led_mode = XPON_LED_OFF;
}

static void xpon_led_set_mode(struct led_classdev *led, u8 *cur, u8 mode,
			      unsigned long period_ms)
{
	unsigned long delay_on = period_ms / 2;
	unsigned long delay_off = period_ms / 2;

	if (!led || *cur == mode)
		return;

	if (*cur == XPON_LED_BLINK) {
		led_set_brightness(led, LED_OFF);
		flush_work(&led->set_brightness_work);
	}

	switch (mode) {
	case XPON_LED_ON:
		led_set_brightness(led, LED_FULL);
		break;
	case XPON_LED_BLINK:
		led_blink_set(led, &delay_on, &delay_off);
		break;
	default:
		led_set_brightness(led, LED_OFF);
		break;
	}
	*cur = mode;
}

void xpon_leds_update(struct xpon_device *xpon, const struct xpon_state *st)
{
	if (!xpon->pon_led || !xpon->los_led || !xpon->fiber_led)
		xpon_leds_try_bind(xpon);

	if (st->los || !st->signal_detect) {
		if (xpon->fiber_led)
			led_set_brightness(xpon->fiber_led, LED_OFF);
		xpon_led_set_mode(xpon->los_led, &xpon->los_led_mode,
				  XPON_LED_BLINK, 1000);
		xpon_led_set_mode(xpon->pon_led, &xpon->pon_led_mode,
				  XPON_LED_OFF, 0);
		return;
	}

	if (xpon->fiber_led)
		led_set_brightness(xpon->fiber_led, LED_FULL);
	xpon_led_set_mode(xpon->los_led, &xpon->los_led_mode, XPON_LED_OFF, 0);

	switch (st->registration) {
	case XPON_REGISTRATION_OPERATIONAL:
		xpon_led_set_mode(xpon->pon_led, &xpon->pon_led_mode,
				  XPON_LED_ON, 0);
		break;
	case XPON_REGISTRATION_DISCOVERY:
	case XPON_REGISTRATION_RANGING:
	case XPON_REGISTRATION_REGISTERING:
	case XPON_REGISTRATION_POPUP:
		xpon_led_set_mode(xpon->pon_led, &xpon->pon_led_mode,
				  XPON_LED_BLINK, 500);
		break;
	default:
		xpon_led_set_mode(xpon->pon_led, &xpon->pon_led_mode,
				  XPON_LED_OFF, 0);
		break;
	}
}

#else

void xpon_leds_try_bind(struct xpon_device *xpon) {}
void xpon_leds_cleanup(struct xpon_device *xpon) {}
void xpon_leds_update(struct xpon_device *xpon, const struct xpon_state *st) {}

#endif
