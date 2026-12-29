// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * PCM1681 ASoC codec driver
 *
 * Copyright (c) StreamUnlimited GmbH 2013
 *	Marek Belisko <marek.belisko@streamunlimited.com>
 */

#include <linux/module.h>
#include <linux/slab.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/iopoll.h>
#include <linux/regmap.h>
#include <linux/of.h>
#include <linux/clk.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include <sound/tlv.h>

#define PCM1681_PCM_FORMATS (SNDRV_PCM_FMTBIT_S16_LE  |		\
			     SNDRV_PCM_FMTBIT_S24_LE)

#define PCM1681_PCM_RATES   (SNDRV_PCM_RATE_8000 | SNDRV_PCM_RATE_16000 | \
			     SNDRV_PCM_RATE_32000 | SNDRV_PCM_RATE_44100  | \
			     SNDRV_PCM_RATE_48000 | SNDRV_PCM_RATE_88200  | \
			     SNDRV_PCM_RATE_96000 | SNDRV_PCM_RATE_192000)

#define PCM1681_SOFT_MUTE_ALL		0xff
#define PCM1681_DEEMPH_RATE_MASK	0x18
#define PCM1681_DEEMPH_MASK		0x01

#define PCM1681_ATT_CONTROL(X)	(X <= 6 ? X : X + 9) /* Attenuation level */
#define PCM1681_SOFT_MUTE	0x07	/* Soft mute control register */
#define PCM1681_DAC_CONTROL	0x08	/* DAC operation control */
#define PCM1681_FMT_CONTROL	0x09	/* Audio interface data format */
#define PCM1681_DEEMPH_CONTROL	0x0a	/* De-emphasis control */
#define PCM1681_ZERO_DETECT_STATUS	0x0e	/* Zero detect status reg */

/*
 * The DAC requires 65536 system clock cycles after the clock is supplied to
 * complete its internal reset sequence before it is ready to be used, which is
 * 64ms at the slowest system clock the device supports. The timeout covers
 * that, the poll interval is short enough to not add much to the far shorter
 * reset of a typical clock.
 */
#define PCM1681_READY_POLL_US		1000
#define PCM1681_READY_TIMEOUT_US	(100 * USEC_PER_MSEC)

static const struct reg_default pcm1681_reg_defaults[] = {
	{ 0x01,	0xff },
	{ 0x02,	0xff },
	{ 0x03,	0xff },
	{ 0x04,	0xff },
	{ 0x05,	0xff },
	{ 0x06,	0xff },
	{ 0x07,	0x00 },
	{ 0x08,	0x00 },
	{ 0x09,	0x05 },
	{ 0x0A,	0x00 },
	{ 0x0B,	0xff },
	{ 0x0C,	0x0f },
	{ 0x0D,	0x00 },
	{ 0x10,	0xff },
	{ 0x11,	0xff },
	{ 0x12,	0x00 },
	{ 0x13,	0x00 },
};

static bool pcm1681_accessible_reg(struct device *dev, unsigned int reg)
{
	return !((reg == 0x00) || (reg == 0x0f));
}

static bool pcm1681_writeable_reg(struct device *dev, unsigned int reg)
{
	return pcm1681_accessible_reg(dev, reg) &&
		(reg != PCM1681_ZERO_DETECT_STATUS);
}

static bool pcm1681_volatile_reg(struct device *dev, unsigned int reg)
{
	/* Status is updated by the hardware and must never be cached */
	return reg == PCM1681_ZERO_DETECT_STATUS;
}

struct pcm1681_private {
	struct regmap *regmap;
	unsigned int format;
	/* Current deemphasis status */
	unsigned int deemph;
	/* Current rate for deemphasis control */
	unsigned int rate;
	struct clk *sck;
	/* The control port answers and the cache has been replayed onto it */
	bool ready;
};

/*
 * The DAC clocks through an internal reset over the 65536 system clock cycles
 * that follow sck appearing, and its control port does not answer until that
 * reset has completed. The device has no way of reporting that it is done, so
 * the control port acknowledging its address is the only indication there is.
 *
 * Nor can the driver pick the moment at which the device has to be reachable:
 * sck is an output of the host interface the DAC is attached to, and there are
 * hosts that only drive it while that interface is running, so the clock can
 * be enabled as far as the clock API is concerned and still not be running.
 * Keep the regmap in cache only mode until the control port has answered, and
 * wait for it from prepare, the first point at which the host interface is
 * known to be set up.
 */
static int pcm1681_ensure_ready(struct pcm1681_private *priv, struct device *dev)
{
	unsigned int val;
	int err = 0, ret;

	if (priv->ready)
		return 0;

	regcache_cache_only(priv->regmap, false);

	/*
	 * The status register is volatile, so the read is not served from the
	 * cache and fails for as long as the device does not answer.
	 */
	ret = read_poll_timeout(regmap_read, err, !err, PCM1681_READY_POLL_US,
				PCM1681_READY_TIMEOUT_US, false, priv->regmap,
				PCM1681_ZERO_DETECT_STATUS, &val);
	if (ret) {
		if (err)
			ret = err;
		goto err_cache_only;
	}

	/*
	 * The reset the device has just come out of left its registers at
	 * their defaults, so only the values that differ from them have to be
	 * replayed, which is what marking the cache dirty asks for.
	 */
	regcache_mark_dirty(priv->regmap);
	ret = regcache_sync(priv->regmap);
	if (ret) {
		dev_err(dev, "Failed to sync regcache: %d\n", ret);
		goto err_cache_only;
	}

	priv->ready = true;

	return 0;

err_cache_only:
	regcache_cache_only(priv->regmap, true);

	return ret;
}

static const int pcm1681_deemph[] = { 44100, 48000, 32000 };

static int pcm1681_set_deemph(struct snd_soc_component *component)
{
	struct pcm1681_private *priv = snd_soc_component_get_drvdata(component);
	int i, val = -1, enable = 0;

	if (priv->deemph) {
		for (i = 0; i < ARRAY_SIZE(pcm1681_deemph); i++) {
			if (pcm1681_deemph[i] == priv->rate) {
				val = i;
				break;
			}
		}
	}

	if (val != -1) {
		regmap_update_bits(priv->regmap, PCM1681_DEEMPH_CONTROL,
				   PCM1681_DEEMPH_RATE_MASK, val << 3);
		enable = 1;
	} else {
		enable = 0;
	}

	/* enable/disable deemphasis functionality */
	return regmap_update_bits(priv->regmap, PCM1681_DEEMPH_CONTROL,
					PCM1681_DEEMPH_MASK, enable);
}

static int pcm1681_get_deemph(struct snd_kcontrol *kcontrol,
			      struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct pcm1681_private *priv = snd_soc_component_get_drvdata(component);

	ucontrol->value.integer.value[0] = priv->deemph;

	return 0;
}

static int pcm1681_put_deemph(struct snd_kcontrol *kcontrol,
			      struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct pcm1681_private *priv = snd_soc_component_get_drvdata(component);

	priv->deemph = ucontrol->value.integer.value[0];

	return pcm1681_set_deemph(component);
}

static int pcm1681_set_dai_fmt(struct snd_soc_dai *codec_dai,
			      unsigned int format)
{
	struct snd_soc_component *component = codec_dai->component;
	struct pcm1681_private *priv = snd_soc_component_get_drvdata(component);

	/* The PCM1681 can only be consumer to all clocks */
	if ((format & SND_SOC_DAIFMT_CLOCK_PROVIDER_MASK) != SND_SOC_DAIFMT_CBC_CFC) {
		dev_err(component->dev, "Invalid clocking mode\n");
		return -EINVAL;
	}

	priv->format = format;

	return 0;
}

static int pcm1681_mute(struct snd_soc_dai *dai, int mute, int direction)
{
	struct snd_soc_component *component = dai->component;
	struct pcm1681_private *priv = snd_soc_component_get_drvdata(component);
	int val;

	if (mute)
		val = PCM1681_SOFT_MUTE_ALL;
	else
		val = 0;

	return regmap_write(priv->regmap, PCM1681_SOFT_MUTE, val);
}

static int pcm1681_prepare(struct snd_pcm_substream *substream,
			   struct snd_soc_dai *dai)
{
	struct snd_soc_component *component = dai->component;
	struct pcm1681_private *priv = snd_soc_component_get_drvdata(component);
	int ret;

	/*
	 * Codec DAIs are prepared after the host ones, so a host interface
	 * that only drives sck while it is running is running by now, and the
	 * device is at most one reset away from answering.
	 */
	ret = pcm1681_ensure_ready(priv, component->dev);
	if (ret)
		dev_err(component->dev,
			"Control port not responding, check sck and the supplies\n");

	return ret;
}

static int pcm1681_hw_params(struct snd_pcm_substream *substream,
			     struct snd_pcm_hw_params *params,
			     struct snd_soc_dai *dai)
{
	struct snd_soc_component *component = dai->component;
	struct pcm1681_private *priv = snd_soc_component_get_drvdata(component);
	int val = 0, ret;

	priv->rate = params_rate(params);

	switch (priv->format & SND_SOC_DAIFMT_FORMAT_MASK) {
	case SND_SOC_DAIFMT_RIGHT_J:
		switch (params_width(params)) {
		case 24:
			val = 0;
			break;
		case 16:
			val = 3;
			break;
		default:
			return -EINVAL;
		}
		break;
	case SND_SOC_DAIFMT_I2S:
		val = 0x04;
		break;
	case SND_SOC_DAIFMT_LEFT_J:
		val = 0x05;
		break;
	case SND_SOC_DAIFMT_DSP_A:
		val = 0x06;
		break;
	default:
		dev_err(component->dev, "Invalid DAI format\n");
		return -EINVAL;
	}

	ret = regmap_update_bits(priv->regmap, PCM1681_FMT_CONTROL, 0x0f, val);
	if (ret < 0)
		return ret;

	return pcm1681_set_deemph(component);
}

static const u64 pcm1681_selectable_formats =
	SND_SOC_POSSIBLE_DAIFMT_I2S	|
	SND_SOC_POSSIBLE_DAIFMT_RIGHT_J	|
	SND_SOC_POSSIBLE_DAIFMT_LEFT_J |
	SND_SOC_POSSIBLE_DAIFMT_DSP_A;

static const struct snd_soc_dai_ops pcm1681_dai_ops = {
	.set_fmt	= pcm1681_set_dai_fmt,
	.hw_params	= pcm1681_hw_params,
	.prepare	= pcm1681_prepare,
	.mute_stream	= pcm1681_mute,
	.auto_selectable_formats	= &pcm1681_selectable_formats,
	.num_auto_selectable_formats	= 1,
	.no_capture_mute = 1,
};

static const struct snd_soc_dapm_widget pcm1681_dapm_widgets[] = {
SND_SOC_DAPM_OUTPUT("VOUT1"),
SND_SOC_DAPM_OUTPUT("VOUT2"),
SND_SOC_DAPM_OUTPUT("VOUT3"),
SND_SOC_DAPM_OUTPUT("VOUT4"),
SND_SOC_DAPM_OUTPUT("VOUT5"),
SND_SOC_DAPM_OUTPUT("VOUT6"),
SND_SOC_DAPM_OUTPUT("VOUT7"),
SND_SOC_DAPM_OUTPUT("VOUT8"),
};

static const struct snd_soc_dapm_route pcm1681_dapm_routes[] = {
	{ "VOUT1", NULL, "Playback" },
	{ "VOUT2", NULL, "Playback" },
	{ "VOUT3", NULL, "Playback" },
	{ "VOUT4", NULL, "Playback" },
	{ "VOUT5", NULL, "Playback" },
	{ "VOUT6", NULL, "Playback" },
	{ "VOUT7", NULL, "Playback" },
	{ "VOUT8", NULL, "Playback" },
};

static const DECLARE_TLV_DB_SCALE(pcm1681_dac_tlv, -6350, 50, 1);

static const struct snd_kcontrol_new pcm1681_controls[] = {
	SOC_DOUBLE_R_TLV("Channel 1/2 Playback Volume",
			PCM1681_ATT_CONTROL(1), PCM1681_ATT_CONTROL(2), 0,
			0x7f, 0, pcm1681_dac_tlv),
	SOC_DOUBLE_R_TLV("Channel 3/4 Playback Volume",
			PCM1681_ATT_CONTROL(3), PCM1681_ATT_CONTROL(4), 0,
			0x7f, 0, pcm1681_dac_tlv),
	SOC_DOUBLE_R_TLV("Channel 5/6 Playback Volume",
			PCM1681_ATT_CONTROL(5), PCM1681_ATT_CONTROL(6), 0,
			0x7f, 0, pcm1681_dac_tlv),
	SOC_DOUBLE_R_TLV("Channel 7/8 Playback Volume",
			PCM1681_ATT_CONTROL(7), PCM1681_ATT_CONTROL(8), 0,
			0x7f, 0, pcm1681_dac_tlv),
	SOC_SINGLE_BOOL_EXT("De-emphasis Switch", 0,
			    pcm1681_get_deemph, pcm1681_put_deemph),
};

static struct snd_soc_dai_driver pcm1681_dai = {
	.name = "pcm1681-hifi",
	.playback = {
		.stream_name = "Playback",
		.channels_min = 2,
		.channels_max = 8,
		.rates = PCM1681_PCM_RATES,
		.formats = PCM1681_PCM_FORMATS,
	},
	.ops = &pcm1681_dai_ops,
};

#ifdef CONFIG_OF
static const struct of_device_id pcm1681_dt_ids[] = {
	{ .compatible = "ti,pcm1681", },
	{ }
};
MODULE_DEVICE_TABLE(of, pcm1681_dt_ids);
#endif

static const struct regmap_config pcm1681_regmap = {
	.reg_bits		= 8,
	.val_bits		= 8,
	.max_register		= 0x13,
	.reg_defaults		= pcm1681_reg_defaults,
	.num_reg_defaults	= ARRAY_SIZE(pcm1681_reg_defaults),
	.writeable_reg		= pcm1681_writeable_reg,
	.readable_reg		= pcm1681_accessible_reg,
	.volatile_reg		= pcm1681_volatile_reg,
	.cache_type		= REGCACHE_MAPLE,
};

static const struct snd_soc_component_driver soc_component_dev_pcm1681 = {
	.controls		= pcm1681_controls,
	.num_controls		= ARRAY_SIZE(pcm1681_controls),
	.dapm_widgets		= pcm1681_dapm_widgets,
	.num_dapm_widgets	= ARRAY_SIZE(pcm1681_dapm_widgets),
	.dapm_routes		= pcm1681_dapm_routes,
	.num_dapm_routes	= ARRAY_SIZE(pcm1681_dapm_routes),
	.use_pmdown_time	= 1,
	.endianness		= 1,
};

static const struct i2c_device_id pcm1681_i2c_id[] = {
	{ .name = "pcm1681" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, pcm1681_i2c_id);

static const char * const pcm1681_supply_names[] = {
	"VCC1", "VCC2", "VDD",
};

static int pcm1681_i2c_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	int ret;
	struct pcm1681_private *priv;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	ret = devm_regulator_bulk_get_enable(dev,
					     ARRAY_SIZE(pcm1681_supply_names),
					     pcm1681_supply_names);
	if (ret)
		return dev_err_probe(dev, ret,
				     "Failed to enable supplies\n");

	priv->sck = devm_clk_get_optional(dev, "sck");
	if (IS_ERR(priv->sck))
		return dev_err_probe(dev, PTR_ERR(priv->sck),
				     "Failed to get sck\n");

	priv->regmap = devm_regmap_init_i2c(client, &pcm1681_regmap);
	if (IS_ERR(priv->regmap)) {
		ret = PTR_ERR(priv->regmap);
		dev_err(dev, "Failed to create regmap: %d\n", ret);
		return ret;
	}

	/* Nothing reaches the DAC until it is known to answer */
	regcache_cache_only(priv->regmap, true);

	/* Must be set before runtime PM is enabled, the callbacks use it */
	i2c_set_clientdata(client, priv);

	ret = clk_prepare_enable(priv->sck);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to enable sck\n");

	/* The clock is on, so hand the now-active device over to runtime PM */
	pm_runtime_set_autosuspend_delay(dev, 100);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);
	pm_runtime_idle(dev);

	ret = devm_snd_soc_register_component(dev,
					      &soc_component_dev_pcm1681,
					      &pcm1681_dai, 1);
	if (ret) {
		dev_err(dev, "Failed to register component: %d\n", ret);
		goto err_pm;
	}

	return 0;

err_pm:
	pm_runtime_dont_use_autosuspend(dev);
	pm_runtime_disable(dev);
	if (!pm_runtime_status_suspended(dev))
		clk_disable_unprepare(priv->sck);
	pm_runtime_set_suspended(dev);

	return ret;
}

static void pcm1681_i2c_remove(struct i2c_client *client)
{
	struct pcm1681_private *priv = i2c_get_clientdata(client);
	struct device *dev = &client->dev;

	pm_runtime_dont_use_autosuspend(dev);
	pm_runtime_disable(dev);
	/* Runtime PM may already have gated the clock */
	if (!pm_runtime_status_suspended(dev))
		clk_disable_unprepare(priv->sck);
	pm_runtime_set_suspended(dev);
}

static int pcm1681_runtime_suspend(struct device *dev)
{
	struct pcm1681_private *priv = dev_get_drvdata(dev);

	/*
	 * Registers lose their contents once the clock is gated, so serve
	 * further access from the cache and replay it on resume.
	 */
	regcache_cache_only(priv->regmap, true);
	regcache_mark_dirty(priv->regmap);
	priv->ready = false;

	clk_disable_unprepare(priv->sck);

	return 0;
}

static int pcm1681_runtime_resume(struct device *dev)
{
	struct pcm1681_private *priv = dev_get_drvdata(dev);
	int ret;

	ret = clk_prepare_enable(priv->sck);
	if (ret) {
		dev_err(dev, "Failed to enable sck: %d\n", ret);
		return ret;
	}

	/*
	 * The cache is replayed from prepare rather than here, because the
	 * device is not necessarily reachable yet and resuming is neither a
	 * reason to fail nor a reason to stall for a clock that may never
	 * start. Nothing needs the device to be reachable until a stream runs.
	 */

	return 0;
}

static DEFINE_RUNTIME_DEV_PM_OPS(pcm1681_pm_ops, pcm1681_runtime_suspend,
				 pcm1681_runtime_resume, NULL);

static struct i2c_driver pcm1681_i2c_driver = {
	.driver = {
		.name	= "pcm1681",
		.of_match_table = of_match_ptr(pcm1681_dt_ids),
		.pm	= pm_ptr(&pcm1681_pm_ops),
	},
	.id_table	= pcm1681_i2c_id,
	.probe		= pcm1681_i2c_probe,
	.remove		= pcm1681_i2c_remove,
};

module_i2c_driver(pcm1681_i2c_driver);

MODULE_DESCRIPTION("Texas Instruments PCM1681 ALSA SoC Codec Driver");
MODULE_AUTHOR("Marek Belisko <marek.belisko@streamunlimited.com>");
MODULE_LICENSE("GPL");
