// SPDX-License-Identifier: GPL-2.0
#include <linux/bitfield.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/leds.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/property.h>
#include <linux/slab.h>

#include "ralink_fe.h"
#include "ralink_esw.h"

struct ralink_esw_led {
	struct ralink_esw	*esw;
	struct net_device	*ndev;
	struct led_classdev	cdev;
	struct mutex		lock;
	u8			port;
	unsigned long		rules;
	bool			hw_control;
};

static void ralink_esw_led_apply(struct ralink_esw_led *led, u8 mode,
				 unsigned long rules, bool hw_control)
{
	u32 reg = RALINK_ESW_PLED(led->port);

	mutex_lock(&led->lock);
	ralink_esw_rmw(led->esw, reg, RALINK_ESW_PLED_MODE,
		       FIELD_PREP(RALINK_ESW_PLED_MODE, mode));
	led->rules = rules;
	led->hw_control = hw_control;
	mutex_unlock(&led->lock);
}

/* ---- brightness / blink API ---- */

static int
ralink_esw_led_brightness_set_blocking(struct led_classdev *cdev,
				enum led_brightness brightness)
{
	struct ralink_esw_led *led =
		container_of(cdev, struct ralink_esw_led, cdev);

	ralink_esw_led_apply(led, brightness ?
			     RALINK_ESW_LED_ON : RALINK_ESW_LED_OFF,
			     0, false);

	return 0;
}

static int ralink_esw_led_blink_set(struct led_classdev *cdev,
		unsigned long *delay_on, unsigned long *delay_off)
{
	struct ralink_esw_led *led =
			container_of(cdev, struct ralink_esw_led, cdev);

	/* Hardware supports only a global blink rate */
	*delay_on = 60;
	*delay_off = 60;

	ralink_esw_led_apply(led, RALINK_ESW_LED_BLINK, 0, false);

	return 0;
}

/* ---- hw_control (netdev trigger offload) ---- */

static int ralink_esw_led_rules_to_mode(unsigned long rules, u8 *mode)
{
	bool tx = test_bit(TRIGGER_NETDEV_TX, &rules);
	bool rx = test_bit(TRIGGER_NETDEV_RX, &rules);
	bool link = test_bit(TRIGGER_NETDEV_LINK, &rules);
	bool l10 = test_bit(TRIGGER_NETDEV_LINK_10, &rules);
	bool l100 = test_bit(TRIGGER_NETDEV_LINK_100, &rules);
	bool l1000 = test_bit(TRIGGER_NETDEV_LINK_1000, &rules);
	bool duplex = test_bit(TRIGGER_NETDEV_FULL_DUPLEX, &rules);

	if (l1000)
		return -EOPNOTSUPP;

	if (l10 && l100)
		return -EOPNOTSUPP;

	/* Speed-specific modes take priority */
	if (l10) {
		if (tx || rx)
			*mode = RALINK_ESW_LED_10M_ACTIVITY;
		else if (link)
			*mode = RALINK_ESW_LED_LINK;
		else
			*mode = RALINK_ESW_LED_10M_ACTIVITY;
		return 0;
	}

	if (l100) {
		if (tx || rx)
			*mode = RALINK_ESW_LED_100M_ACTIVITY;
		else if (link)
			*mode = RALINK_ESW_LED_100M;
		else
			*mode = RALINK_ESW_LED_100M_ACTIVITY;
		return 0;
	}

	if (duplex && (tx || rx))
		return -EOPNOTSUPP;

	if (duplex) {
		*mode = RALINK_ESW_LED_DUPLEX;
		return 0;
	}

	if ((tx || rx) && link) {
		*mode = RALINK_ESW_LED_LINK_ACTIVITY;
		return 0;
	}

	if (tx || rx) {
		*mode = RALINK_ESW_LED_ACTIVITY;
		return 0;
	}

	if (link) {
		*mode = RALINK_ESW_LED_LINK;
		return 0;
	}

	if (!rules)
		return -EOPNOTSUPP;

	return -EOPNOTSUPP;
}

static int
ralink_esw_led_hw_control_is_supported(struct led_classdev *cdev,
					unsigned long rules)
{
	u8 mode;

	return ralink_esw_led_rules_to_mode(rules, &mode);
}

static int ralink_esw_led_hw_control_set(struct led_classdev *cdev,
					unsigned long rules)
{
	struct ralink_esw_led *led =
			container_of(cdev, struct ralink_esw_led, cdev);
	u8 mode;
	int ret;

	ret = ralink_esw_led_rules_to_mode(rules, &mode);
	if (ret)
		return ret;

	ralink_esw_led_apply(led, mode, rules, true);

	return 0;
}

static int ralink_esw_led_hw_control_get(struct led_classdev *cdev,
						unsigned long *rules)
{
	struct ralink_esw_led *led =
			container_of(cdev, struct ralink_esw_led, cdev);
	int ret = 0;

	mutex_lock(&led->lock);
	if (led->hw_control)
		*rules = led->rules;
	else
		ret = -EINVAL;
	mutex_unlock(&led->lock);

	return ret;
}

static struct device *
ralink_esw_led_hw_control_get_device(struct led_classdev *cdev)
{
	struct ralink_esw_led *led =
			container_of(cdev, struct ralink_esw_led, cdev);

	return &led->ndev->dev;
}

static void ralink_esw_led_default(struct ralink_esw_led *led,
				   struct fwnode_handle *fwnode)
{
	unsigned long rules = BIT(TRIGGER_NETDEV_LINK) |
			      BIT(TRIGGER_NETDEV_TX) |
			      BIT(TRIGGER_NETDEV_RX);

	/* An absent default-state retains the ESW's link/activity mode. */
	if (fwnode_property_present(fwnode, "default-state")) {
		switch (led_init_default_state_get(fwnode)) {
		case LEDS_DEFSTATE_ON:
			led->cdev.brightness = 1;
			ralink_esw_led_apply(led, RALINK_ESW_LED_ON, 0, false);
			return;
		case LEDS_DEFSTATE_OFF:
			led->cdev.brightness = 0;
			ralink_esw_led_apply(led, RALINK_ESW_LED_OFF, 0, false);
			return;
		case LEDS_DEFSTATE_KEEP:
		default:
			break;
		}
	}

	/* The ESW core has already programmed the hardware default. */
	led->cdev.brightness = 1;
	led->rules = rules;
	led->hw_control = true;
}

int ralink_esw_leds_probe(struct ralink_fe_priv *priv)
{
	struct ralink_esw *esw = priv->esw;
	struct device *dev = esw->dev;
	struct fwnode_handle *leds, *fwnode;

	leds = fwnode_get_named_child_node(of_fwnode_handle(esw->np),
					   "leds");
	if (!leds)
		return 0;

	fwnode_for_each_child_node(leds, fwnode) {
		struct led_init_data init_data = {};
		struct ralink_esw_led *led;
		struct ralink_port *port;
		u32 reg;
		int ret;

		if (!fwnode_device_is_available(fwnode))
			continue;

		if (fwnode_property_read_u32(fwnode, "reg", &reg) ||
		    reg >= ARRAY_SIZE(esw->leds) ||
		    !(esw->user_port_mask & BIT(reg))) {
			dev_warn(dev, "invalid ESW LED port\n");
			continue;
		}

		if (esw->leds[reg]) {
			dev_warn(dev, "duplicate ESW LED port %u\n", reg);
			continue;
		}

		port = priv->ports[reg];
		if (!port)
			continue;

		led = devm_kzalloc(dev, sizeof(*led), GFP_KERNEL);
		if (!led)
			continue;

		led->esw = esw;
		led->ndev = port->ndev;
		led->port = reg;
		mutex_init(&led->lock);

		led->cdev.max_brightness = 1;
		led->cdev.brightness_set_blocking =
				ralink_esw_led_brightness_set_blocking;
		led->cdev.blink_set = ralink_esw_led_blink_set;

		led->cdev.hw_control_is_supported =
				ralink_esw_led_hw_control_is_supported;
		led->cdev.hw_control_set =
				ralink_esw_led_hw_control_set;
		led->cdev.hw_control_get =
				ralink_esw_led_hw_control_get;
		led->cdev.hw_control_get_device =
				ralink_esw_led_hw_control_get_device;
		led->cdev.hw_control_trigger = "netdev";

		init_data.fwnode = fwnode;
		ralink_esw_led_default(led, fwnode);

		ret = devm_led_classdev_register_ext(dev, &led->cdev,
						    &init_data);
		if (ret) {
			dev_warn(dev, "failed to register LED %u: %d\n",
				 reg, ret);
			devm_kfree(dev, led);
			continue;
		}

		esw->leds[reg] = led;
	}

	fwnode_handle_put(leds);

	return 0;
}

void ralink_esw_leds_remove(struct ralink_fe_priv *priv)
{
	struct ralink_esw *esw = priv->esw;
	int i;

	if (!esw)
		return;

	for (i = 0; i < ARRAY_SIZE(esw->leds); i++) {
		struct ralink_esw_led *led = esw->leds[i];

		if (!led)
			continue;

		devm_led_classdev_unregister(esw->dev, &led->cdev);
		esw->leds[i] = NULL;
		devm_kfree(esw->dev, led);
	}
}
