// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2023, Nikita Travkin <nikita@trvn.ru>
 */

#include <linux/errno.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/timekeeping.h>
#include <linux/mod_devicetable.h>
#include <linux/iio/consumer.h>
#include <linux/workqueue.h>
#include <linux/container_of.h>

#define PM8916_PERPH_TYPE 0x04
#define PM8916_BMS_VM_TYPE 0x020D

#define PM8916_SEC_ACCESS 0xD0
#define PM8916_SEC_MAGIC 0xA5

#define PM8916_BMS_VM_STATUS1 0x08
#define PM8916_BMS_VM_FSM_STATE(x) (((x) & 0b00111000) >> 3)
#define PM8916_BMS_VM_FSM_STATE_S2 0x2

#define PM8916_BMS_VM_MODE_CTL 0x40
#define PM8916_BMS_VM_MODE_FORCE_S3 (BIT(0) | BIT(1))
#define PM8916_BMS_VM_MODE_NORMAL (BIT(1) | BIT(3))

#define PM8916_BMS_VM_EN_CTL 0x46
#define PM8916_BMS_ENABLED BIT(7)

#define PM8916_BMS_VM_FIFO_LENGTH_CTL 0x47
#define PM8916_BMS_VM_S1_SAMPLE_INTERVAL_CTL 0x55
#define PM8916_BMS_VM_S2_SAMPLE_INTERVAL_CTL 0x56
#define PM8916_BMS_VM_S3_S7_OCV_DATA0 0x6A
#define PM8916_BMS_VM_BMS_FIFO_REG_0_LSB 0xC0

/* Using only 1 fifo is broken in hardware */
#define PM8916_BMS_VM_FIFO_COUNT 2 /* 2 .. 8 */

#define PM8916_BMS_VM_S1_SAMPLE_INTERVAL 10
#define PM8916_BMS_VM_S2_SAMPLE_INTERVAL 10

/*
 * The BMS-VM only measures battery voltage.  Using the instantaneous
 * terminal voltage directly for capacity causes large jumps when the load or
 * charger current changes.  Filter the voltage, convert it through the OCV
 * table and limit the reported capacity to at most one percent per update
 * (one percent per 30 seconds, i.e. at most 2% per minute).
 */
#define PM8916_BMS_VM_SOC_UPDATE_MS 30000
#define PM8916_BMS_VM_SOC_STEP 1
#define PM8916_BMS_VM_SOC_DEADBAND 2

struct pm8916_bms_vm_battery {
	struct device *dev;
	struct power_supply *battery;
	struct power_supply_battery_info *info;
	struct iio_channel *vbat_chan;
	struct regmap *regmap;
	unsigned int reg;
	unsigned int last_ocv;
	time64_t last_ocv_time;
	unsigned int vbat_now;
	unsigned int fake_ocv;
	struct delayed_work soc_work;
	unsigned int vbat_filtered;
	int capacity;
};

static unsigned int pm8916_bms_vm_voltage(unsigned int raw)
{
	return raw * 300 - 100000;
}

static int pm8916_bms_vm_read_vbat(struct pm8916_bms_vm_battery *bat, int *uv)
{
	int ret;

	if (!bat->vbat_chan)
		return -ENODEV;

	ret = iio_read_channel_processed(bat->vbat_chan, uv);
	if (ret < 0)
		return ret;

	if (*uv <= 0)
		return -EINVAL;

	bat->vbat_now = *uv;
	return 0;
}

static int pm8916_bms_vm_vbat_to_capacity(struct pm8916_bms_vm_battery *bat, int vbat)
{
	struct power_supply_battery_info *info = bat->info;
	s64 range;
	int soc;

	if (!info)
		return 50;

	soc = power_supply_batinfo_ocv2cap(info, vbat, 25);
	if (soc >= 0)
		return clamp_t(int, soc, 0, 100);

	if (info->voltage_max_design_uv > info->voltage_min_design_uv) {
		range = info->voltage_max_design_uv - info->voltage_min_design_uv;
		soc = (int)div_s64((s64)(vbat - info->voltage_min_design_uv) * 100, range);
		return clamp_t(int, soc, 0, 100);
	}
	return 50;
}

static void pm8916_bms_vm_update_capacity(struct pm8916_bms_vm_battery *bat)
{
	int vbat, target, capacity;

	if (pm8916_bms_vm_read_vbat(bat, &vbat))
		vbat = bat->vbat_now;

	if (!bat->vbat_filtered)
		bat->vbat_filtered = vbat;
	else
		bat->vbat_filtered = (bat->vbat_filtered * 3 + vbat) / 4;

	target = pm8916_bms_vm_vbat_to_capacity(bat, bat->vbat_filtered);
	capacity = READ_ONCE(bat->capacity);
	if (target > capacity) {
		if ((target - capacity) >= PM8916_BMS_VM_SOC_DEADBAND || target == 100)
			capacity = min(capacity + PM8916_BMS_VM_SOC_STEP, target);
	} else if (target < capacity) {
		if ((capacity - target) >= PM8916_BMS_VM_SOC_DEADBAND || target == 0)
			capacity = max(capacity - PM8916_BMS_VM_SOC_STEP, target);
	}
	capacity = clamp_t(int, capacity, 0, 100);
	if (capacity != READ_ONCE(bat->capacity)) {
		WRITE_ONCE(bat->capacity, capacity);
		power_supply_changed(bat->battery);
	}
}

static void pm8916_bms_vm_soc_work(struct work_struct *work)
{
	struct pm8916_bms_vm_battery *bat = container_of(work,
		struct pm8916_bms_vm_battery, soc_work.work);

	pm8916_bms_vm_update_capacity(bat);
	schedule_delayed_work(&bat->soc_work, msecs_to_jiffies(PM8916_BMS_VM_SOC_UPDATE_MS));
}

static int pm8916_bms_vm_battery_get_property(struct power_supply *psy,
					      enum power_supply_property psp,
					      union power_supply_propval *val)
{
	struct pm8916_bms_vm_battery *bat = power_supply_get_drvdata(psy);
	struct power_supply_battery_info *info = bat->info;
	int supplied, vbat;

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		supplied = power_supply_am_i_supplied(psy);

		if (supplied < 0 && supplied != -ENODEV)
			return supplied;
		else if (supplied && supplied != -ENODEV)
			val->intval = POWER_SUPPLY_STATUS_CHARGING;
		else
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
		return 0;

	case POWER_SUPPLY_PROP_HEALTH:
		if (pm8916_bms_vm_read_vbat(bat, &vbat))
			vbat = bat->vbat_now;

		if (vbat < info->voltage_min_design_uv)
			val->intval = POWER_SUPPLY_HEALTH_DEAD;
		else if (vbat > info->voltage_max_design_uv + 100000)
			val->intval = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
		else
			val->intval = POWER_SUPPLY_HEALTH_GOOD;
		return 0;

	case POWER_SUPPLY_PROP_CAPACITY:
		val->intval = READ_ONCE(bat->capacity);
		return 0;

	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		pm8916_bms_vm_read_vbat(bat, &vbat);
		val->intval = bat->vbat_now;
		return 0;

	case POWER_SUPPLY_PROP_VOLTAGE_OCV:
		/*
		 * Hardware only reliably measures OCV when the system is off or suspended.
		 * We expose the last known OCV value on boot, invalidating it after 180 seconds.
		 */
		if (ktime_get_seconds() - bat->last_ocv_time > 180)
			return -ENODATA;

		val->intval = bat->last_ocv;
		return 0;

	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = 1;
		return 0;

	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LION;
		return 0;

	case POWER_SUPPLY_PROP_TEMP:
		val->intval = 250;
		return 0;

	default:
		return -EINVAL;
	}
}

static enum power_supply_property pm8916_bms_vm_battery_properties[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_OCV,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_TEMP,
};

static irqreturn_t pm8916_bms_vm_fifo_update_done_irq(int irq, void *data)
{
	struct pm8916_bms_vm_battery *bat = data;
	u16 vbat_data[PM8916_BMS_VM_FIFO_COUNT];
	unsigned int tmp = 0;
	int i, ret, vbat;

	ret = regmap_bulk_read(bat->regmap, bat->reg + PM8916_BMS_VM_BMS_FIFO_REG_0_LSB,
			       &vbat_data, PM8916_BMS_VM_FIFO_COUNT * 2);
	if (ret)
		return IRQ_HANDLED;

	for (i = 0; i < PM8916_BMS_VM_FIFO_COUNT; i++) {
		tmp = pm8916_bms_vm_voltage(vbat_data[i]);
		bat->vbat_now = tmp;
	}

	pm8916_bms_vm_read_vbat(bat, &vbat);

	regmap_write(bat->regmap, bat->reg + PM8916_BMS_VM_STATUS1, 0);
	regmap_read(bat->regmap, bat->reg + PM8916_BMS_VM_STATUS1, &tmp);

	power_supply_changed(bat->battery);

	return IRQ_HANDLED;
}

static const struct power_supply_desc pm8916_bms_vm_battery_psy_desc = {
	.name = "battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = pm8916_bms_vm_battery_properties,
	.num_properties = ARRAY_SIZE(pm8916_bms_vm_battery_properties),
	.get_property = pm8916_bms_vm_battery_get_property,
};

static int pm8916_bms_vm_battery_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct pm8916_bms_vm_battery *bat;
	struct power_supply_config psy_cfg = {};
	int ret, irq, vbat;
	unsigned int tmp;

	bat = devm_kzalloc(dev, sizeof(*bat), GFP_KERNEL);
	if (!bat)
		return -ENOMEM;

	bat->dev = dev;

	bat->regmap = dev_get_regmap(pdev->dev.parent, NULL);
	if (!bat->regmap)
		return -ENODEV;

	ret = device_property_read_u32(dev, "reg", &bat->reg);
	if (ret < 0)
		return -EINVAL;

	ret = regmap_bulk_read(bat->regmap, bat->reg + PM8916_PERPH_TYPE, &tmp, 2);
	if (ret)
		goto comm_error;

	if (tmp != PM8916_BMS_VM_TYPE)
		return dev_err_probe(dev, -ENODEV, "Device reported wrong type: 0x%X\n", tmp);

	ret = regmap_write(bat->regmap, bat->reg + PM8916_BMS_VM_S1_SAMPLE_INTERVAL_CTL,
			   PM8916_BMS_VM_S1_SAMPLE_INTERVAL);
	if (ret)
		goto comm_error;
	ret = regmap_write(bat->regmap, bat->reg + PM8916_BMS_VM_S2_SAMPLE_INTERVAL_CTL,
			   PM8916_BMS_VM_S2_SAMPLE_INTERVAL);
	if (ret)
		goto comm_error;
	ret = regmap_write(bat->regmap, bat->reg + PM8916_BMS_VM_FIFO_LENGTH_CTL,
			   PM8916_BMS_VM_FIFO_COUNT << 4 | PM8916_BMS_VM_FIFO_COUNT);
	if (ret)
		goto comm_error;
	ret = regmap_write(bat->regmap,
			   bat->reg + PM8916_BMS_VM_EN_CTL, PM8916_BMS_ENABLED);
	if (ret)
		goto comm_error;

	ret = regmap_bulk_read(bat->regmap,
			       bat->reg + PM8916_BMS_VM_S3_S7_OCV_DATA0, &tmp, 2);
	if (ret)
		goto comm_error;

	bat->last_ocv_time = ktime_get_seconds();
	bat->last_ocv = pm8916_bms_vm_voltage(tmp);
	bat->vbat_now = bat->last_ocv;
	bat->fake_ocv = bat->last_ocv;

	bat->vbat_chan = devm_iio_channel_get(dev, "vbat");
	if (IS_ERR(bat->vbat_chan))
		return dev_err_probe(dev, PTR_ERR(bat->vbat_chan),
				     "Unable to get vbat channel\n");

	psy_cfg.drv_data = bat;
	psy_cfg.of_node = dev->of_node;

	bat->battery = devm_power_supply_register(dev, &pm8916_bms_vm_battery_psy_desc, &psy_cfg);
	if (IS_ERR(bat->battery))
		return dev_err_probe(dev, PTR_ERR(bat->battery), "Unable to register battery\n");

	ret = power_supply_get_battery_info(bat->battery, &bat->info);
	if (ret)
		return dev_err_probe(dev, ret, "Unable to get battery info\n");

	if (pm8916_bms_vm_read_vbat(bat, &vbat))
		vbat = bat->vbat_now;
	bat->vbat_filtered = vbat;
	if (bat->last_ocv >= bat->info->voltage_min_design_uv &&
	    bat->last_ocv <= bat->info->voltage_max_design_uv + 100000)
		bat->capacity = pm8916_bms_vm_vbat_to_capacity(bat, bat->last_ocv);
	else
		bat->capacity = pm8916_bms_vm_vbat_to_capacity(bat, vbat);

	irq = platform_get_irq_byname(pdev, "fifo");
	if (irq < 0)
		return irq;

	ret = devm_request_threaded_irq(dev, irq, NULL, pm8916_bms_vm_fifo_update_done_irq,
					IRQF_ONESHOT, "pm8916_vm_bms", bat);
	if (ret)
		return ret;

	INIT_DELAYED_WORK(&bat->soc_work, pm8916_bms_vm_soc_work);
	schedule_delayed_work(&bat->soc_work, msecs_to_jiffies(PM8916_BMS_VM_SOC_UPDATE_MS));
	platform_set_drvdata(pdev, bat);

	return 0;

comm_error:
	return dev_err_probe(dev, ret, "Unable to communicate with device\n");
}

static int pm8916_bms_vm_battery_suspend(struct platform_device *pdev, pm_message_t state)
{
	struct pm8916_bms_vm_battery *bat = platform_get_drvdata(pdev);
	int ret;

	cancel_delayed_work_sync(&bat->soc_work);

	/*
	 * Due to a hardware quirk the FSM doesn't switch states normally.
	 * Instead we unlock the debug registers and force S3 (Measure OCV/Sleep)
	 * mode every time we suspend.
	 */

	ret = regmap_write(bat->regmap,
			   bat->reg + PM8916_SEC_ACCESS, PM8916_SEC_MAGIC);
	if (ret)
		goto error;
	ret = regmap_write(bat->regmap,
			   bat->reg + PM8916_BMS_VM_MODE_CTL, PM8916_BMS_VM_MODE_FORCE_S3);
	if (ret)
		goto error;

	return 0;

error:
	dev_err(bat->dev, "Failed to force S3 mode: %pe\n", ERR_PTR(ret));
	return ret;
}

static int pm8916_bms_vm_battery_resume(struct platform_device *pdev)
{
	struct pm8916_bms_vm_battery *bat = platform_get_drvdata(pdev);
	int ret, vbat;
	unsigned int tmp;

	ret = regmap_bulk_read(bat->regmap,
			       bat->reg + PM8916_BMS_VM_S3_S7_OCV_DATA0, &tmp, 2);

	bat->last_ocv_time = ktime_get_seconds();
	bat->last_ocv = pm8916_bms_vm_voltage(tmp);
	bat->fake_ocv = bat->last_ocv;

	ret = regmap_write(bat->regmap,
			   bat->reg + PM8916_SEC_ACCESS, PM8916_SEC_MAGIC);
	if (ret)
		goto error;
	ret = regmap_write(bat->regmap,
			   bat->reg + PM8916_BMS_VM_MODE_CTL, PM8916_BMS_VM_MODE_NORMAL);
	if (ret)
		goto error;

	if (pm8916_bms_vm_read_vbat(bat, &vbat) == 0 && vbat > 0)
		bat->vbat_filtered = vbat;
	else if (bat->last_ocv)
		bat->vbat_filtered = bat->last_ocv;
	schedule_delayed_work(&bat->soc_work, msecs_to_jiffies(PM8916_BMS_VM_SOC_UPDATE_MS));

	return 0;

error:
	dev_err(bat->dev, "Failed to return normal mode: %pe\n", ERR_PTR(ret));
	return ret;
}

static const struct of_device_id pm8916_bms_vm_battery_of_match[] = {
	{ .compatible = "qcom,pm8916-bms-vm", },
	{}
};
MODULE_DEVICE_TABLE(of, pm8916_bms_vm_battery_of_match);

static struct platform_driver pm8916_bms_vm_battery_driver = {
	.driver = {
		.name = "pm8916-bms-vm",
		.of_match_table = pm8916_bms_vm_battery_of_match,
	},
	.probe = pm8916_bms_vm_battery_probe,
	.suspend = pm8916_bms_vm_battery_suspend,
	.resume = pm8916_bms_vm_battery_resume,
};
module_platform_driver(pm8916_bms_vm_battery_driver);

MODULE_DESCRIPTION("pm8916 BMS-VM driver");
MODULE_AUTHOR("Nikita Travkin <nikita@trvn.ru>");
MODULE_LICENSE("GPL");
