// SPDX-License-Identifier: GPL-2.0-only
#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <sound/cs35l41.h>
#include <sound/soc.h>
#include <sound/soc-dapm.h>

#define TDM_0_SLOTS		4
#define TDM_0_SLOT_WIDTH	32
#define TDM_0_RATE		48000
#define TDM_0_BCLK		(TDM_0_RATE * TDM_0_SLOTS * TDM_0_SLOT_WIDTH)
#define NUM_AMPS		2

static const unsigned int amp_rx_slots[NUM_AMPS][2] = {
	{ 0, 1 },
	{ 1, 0 },
};

struct zumapro_card {
	struct snd_soc_card card;
	struct snd_soc_dai_link link;
};

static int speaker_init(struct snd_soc_pcm_runtime *rtd)
{
	struct snd_soc_dai *dai;
	int i, ret;

	for_each_rtd_codec_dais(rtd, i, dai) {
		ret = snd_soc_dai_set_tdm_slot(dai, GENMASK(1, 0), GENMASK(1, 0), TDM_0_SLOTS,
					       TDM_0_SLOT_WIDTH);
		if (!ret)
			ret = snd_soc_dai_set_channel_map(dai, 0, NULL,
							  ARRAY_SIZE(amp_rx_slots[i]),
							  amp_rx_slots[i]);
		if (ret)
			return ret;
	}
	return 0;
}

static int speaker_hw_params(struct snd_pcm_substream *substream, struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *dai;
	int i, ret;

	for_each_rtd_codec_dais(rtd, i, dai) {
		ret = snd_soc_component_set_sysclk(dai->component, CS35L41_CLKID_SCLK, 0,
						   TDM_0_BCLK, SND_SOC_CLOCK_IN);
		if (!ret)
			ret = snd_soc_dai_set_sysclk(dai, CS35L41_CLKID_SCLK, TDM_0_BCLK,
						     SND_SOC_CLOCK_IN);
		if (ret)
			return ret;
	}
	return 0;
}

static const struct snd_soc_ops speaker_ops = {
	.hw_params = speaker_hw_params,
};

static const struct snd_soc_dapm_widget card_widgets[] = {
	SND_SOC_DAPM_SPK("Left Speaker", NULL),
	SND_SOC_DAPM_SPK("Right Speaker", NULL),
};

static const struct snd_soc_dapm_route card_routes[] = {
	{ "Left Speaker", NULL, "L SPK" },
	{ "Right Speaker", NULL, "R SPK" },
};

static const struct snd_kcontrol_new card_controls[] = {
	SOC_DAPM_PIN_SWITCH("Left Speaker"),
	SOC_DAPM_PIN_SWITCH("Right Speaker"),
};

static int card_late_probe(struct snd_soc_card *card)
{
	struct snd_soc_dapm_context *dapm = snd_soc_card_to_dapm(card);

	snd_soc_dapm_disable_pin(dapm, "Left Speaker");
	snd_soc_dapm_disable_pin(dapm, "Right Speaker");
	return snd_soc_dapm_sync(dapm);
}

static void put_cpus(void *link)
{
	snd_soc_of_put_dai_link_cpus(link);
}

static void put_codecs(void *link)
{
	snd_soc_of_put_dai_link_codecs(link);
}

static int parse_cpu(struct device *dev, struct snd_soc_dai_link *link)
{
	struct device_node *cpu __free(device_node) = of_get_child_by_name(dev->of_node, "cpu");
	int ret = snd_soc_of_get_dai_link_cpus(dev, cpu, link);

	if (ret)
		return dev_err_probe(dev, ret, "cannot get the AoC DAI\n");
	return devm_add_action_or_reset(dev, put_cpus, link);
}

static int parse_amps(struct device *dev, struct snd_soc_dai_link *link)
{
	struct device_node *codec __free(device_node) = of_get_child_by_name(dev->of_node, "codec");
	int ret = snd_soc_of_get_dai_link_codecs(dev, codec, link);

	if (ret)
		return dev_err_probe(dev, ret, "cannot get the amplifiers\n");
	ret = devm_add_action_or_reset(dev, put_codecs, link);
	if (!ret && link->num_codecs != NUM_AMPS)
		ret = dev_err_probe(dev, -EINVAL, "expected %u amplifiers\n", NUM_AMPS);
	return ret;
}

static int zumapro_card_probe(struct platform_device *pdev)
{
	struct zumapro_card *priv = devm_kzalloc(&pdev->dev, sizeof(*priv), GFP_KERNEL);
	struct device *dev = &pdev->dev;
	int ret;

	if (!priv)
		return -ENOMEM;
	priv->link = (struct snd_soc_dai_link) {
		.name = "Speaker",
		.stream_name = "Speaker Playback",
		.dai_fmt = SND_SOC_DAIFMT_DSP_A | SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_CBC_CFC,
		.init = speaker_init,
		.ops = &speaker_ops,
		.playback_only = 1,
		.nonatomic = 1,
		.ignore_pmdown_time = 1,
	};
	priv->card = (struct snd_soc_card) {
		.dev = dev,
		.owner = THIS_MODULE,
		.dai_link = &priv->link,
		.num_links = 1,
		.dapm_widgets = card_widgets,
		.num_dapm_widgets = ARRAY_SIZE(card_widgets),
		.dapm_routes = card_routes,
		.num_dapm_routes = ARRAY_SIZE(card_routes),
		.controls = card_controls,
		.num_controls = ARRAY_SIZE(card_controls),
		.late_probe = card_late_probe,
	};
	ret = snd_soc_of_parse_card_name(&priv->card, "model");
	if (!ret)
		ret = parse_cpu(dev, &priv->link);
	if (!ret)
		ret = parse_amps(dev, &priv->link);
	if (!ret)
		ret = devm_snd_soc_register_card(dev, &priv->card);
	return ret;
}

static const struct of_device_id zumapro_card_of_match[] = {
	{ .compatible = "google,zumapro-cs35l41-sound" },
	{}
};
MODULE_DEVICE_TABLE(of, zumapro_card_of_match);

static struct platform_driver zumapro_card_driver = {
	.probe = zumapro_card_probe,
	.driver = {
		.name = "zumapro-cs35l41",
		.of_match_table = zumapro_card_of_match,
		.pm = &snd_soc_pm_ops,
	},
};
module_platform_driver(zumapro_card_driver);

MODULE_DESCRIPTION("Google zumapro sound card with CS35L41 speaker amplifiers");
MODULE_LICENSE("GPL");
