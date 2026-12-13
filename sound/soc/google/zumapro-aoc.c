// SPDX-License-Identifier: GPL-2.0-only
#include <linux/bits.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/jiffies.h>
#include <linux/math.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/string.h>
#include <linux/workqueue.h>
#include <sound/pcm-indirect.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#define AOC_IPC_OFFSET				0x1c00000
#define AOC_MAGIC				0xa0c00a0c
#define AOC_MAX_ENDPOINTS			200
#define AOC_VERSION_LENGTH			48
#define AOC_SERVICE_NAME_LENGTH			32
#define AOC_UP					0
#define AOC_DOWN				1

#define MB_INTGR0				0x0020
#define AUDIO_OUTPUT_CONTROL_DOORBELL		BIT(0)

#define DATA_TYPE_CMD				0
#define CMD_AUDIO_OUTPUT_SOURCE_ID		201
#define CMD_AUDIO_OUTPUT_EP_SETUP_ID		206
#define CMD_AUDIO_OUTPUT_BIND2_ID		271
#define CMD_AUDIO_OUTPUT_EP_SETUP2_ID		298
#define CMD_POLL_US				100
#define CMD_TIMEOUT_US				(500 * USEC_PER_MSEC)
#define MESSAGE_MAX				128

#define SINK_SPEAKER				0
#define SOURCE_PLAYBACK1			1
#define ENTRYPOINT_MODE_PLAYBACK		0
#define PLAYBACK_WATERMARK_DEFAULT		48000
#define WIDTH_16_BIT				1
#define SR_48KHZ				5
#define FRMT_FIXED_POINT			1

#define PLAYBACK_CHANNELS			2
#define PLAYBACK_RATE				48000
#define PLAYBACK_BLOCK_BYTES			192
#define PLAYBACK_PERIOD_BYTES_MIN		1920
#define PLAYBACK_PERIOD_BYTES_MAX		7680
#define PLAYBACK_PERIODS_MAX			16

struct aoc_control_block {
	uint32_t magic;
	uint32_t fw_version;
	uint32_t hw_version;
	uint32_t status;
	uint64_t supported_features;
	uint32_t services;
	uint32_t service_size;
	uint32_t services_offset;
	uint8_t fw_version_name[AOC_VERSION_LENGTH];
	uint8_t hw_version_name[AOC_VERSION_LENGTH];
	uint64_t system_clock_offset;
} __packed __aligned(4);

struct aoc_ipc_memory_region {
	uint32_t offset;
	uint32_t size;
	uint32_t slots;
	uint32_t tx;
	uint32_t rx;
	uint32_t wp;
	uint32_t rp;
} __packed __aligned(4);

struct aoc_ipc_service_header {
	char name[AOC_SERVICE_NAME_LENGTH];
	uint32_t flags;
	struct aoc_ipc_memory_region regions[2];
} __packed __aligned(4);

struct aoc_ipc_message_header {
	uint16_t length;
	uint16_t reserved[3];
} __packed;

struct cmd_hdr {
	uint8_t type;
	uint8_t cntr;
	uint16_t len;
	uint16_t id;
	int16_t reply;
} __packed;

struct cmd_audio_output_source {
	struct cmd_hdr parent;
	uint8_t source;
	uint8_t on;
} __packed;

struct cmd_audio_output_bind {
	struct cmd_hdr parent;
	uint8_t src;
	uint8_t dst;
	uint8_t bind;
} __packed;

struct cmd_audio_output_ep_setup {
	struct cmd_hdr parent;
	uint32_t address;
	uint32_t watermark;
	uint32_t length;
	uint8_t chan;
	uint8_t bits;
	uint8_t sr;
	uint8_t format;
	uint8_t offset;
	uint8_t channel;
	uint8_t wraparound;
	uint8_t mode;
} __packed;

struct cmd_audio_output_ep_setup2 {
	struct cmd_hdr parent;
	uint8_t channel;
	uint32_t buffer_size;
	uint32_t period_size;
	uint8_t mode;
} __packed;

static_assert(sizeof(struct cmd_audio_output_ep_setup) == 28);
static_assert(sizeof(struct cmd_audio_output_ep_setup2) == 18);

struct aoc_queue {
	void __iomem *region;
	void __iomem *data;
	uint32_t size;
	uint32_t slots;
};

struct zumapro_aoc {
	struct device *dev;
	void __iomem *mbox;
	void __iomem *ipc;
	size_t ipc_size;

	struct mutex cmd_lock;	/* serialises command and reply on the control queues */
	struct aoc_queue ctl_up;
	struct aoc_queue ctl_down;
	uint8_t cntr;

	struct aoc_queue ring;
	struct snd_pcm_substream *substream;
	struct snd_pcm_indirect pcm;
	struct delayed_work period_work;
	unsigned long poll_jiffies;
	uint32_t period_bytes;
	uint32_t period_rx;
	uint32_t ring_rx;
	uint32_t ring_pos;
	bool bound;
	bool running;
};

static uint32_t queue_get(const struct aoc_queue *q, size_t field)
{
	return readl(q->region + field);
}

static uint32_t queue_tx(const struct aoc_queue *q)
{
	return queue_get(q, offsetof(struct aoc_ipc_memory_region, tx));
}

static uint32_t queue_rx(const struct aoc_queue *q)
{
	return queue_get(q, offsetof(struct aoc_ipc_memory_region, rx));
}

static uint32_t queue_wp(const struct aoc_queue *q)
{
	return queue_get(q, offsetof(struct aoc_ipc_memory_region, wp));
}

static void queue_advance(const struct aoc_queue *q, size_t count_field, size_t pos_field,
			  uint32_t amount)
{
	uint32_t count = queue_get(q, count_field);
	uint32_t pos = queue_get(q, pos_field);

	mb();
	writel(count + amount, q->region + count_field);
	writel((pos + amount) % q->size, q->region + pos_field);
}

static void queue_advance_tx(const struct aoc_queue *q, uint32_t amount)
{
	queue_advance(q, offsetof(struct aoc_ipc_memory_region, tx),
		      offsetof(struct aoc_ipc_memory_region, wp), amount);
}

static void queue_advance_rx(const struct aoc_queue *q, uint32_t amount)
{
	queue_advance(q, offsetof(struct aoc_ipc_memory_region, rx),
		      offsetof(struct aoc_ipc_memory_region, rp), amount);
}

static int queue_read(const struct aoc_queue *q, void *buf, size_t size)
{
	struct aoc_ipc_message_header hdr;
	void __iomem *slot;
	size_t len;

	if (queue_tx(q) == queue_rx(q))
		return -EAGAIN;
	slot = q->data + (queue_rx(q) % q->slots) * q->size;
	memcpy_fromio(&hdr, slot, sizeof(hdr));
	len = min3((size_t)hdr.length, size, (size_t)q->size - sizeof(hdr));
	memcpy_fromio(buf, slot + sizeof(hdr), len);
	queue_advance_rx(q, 1);
	return len;
}

static int queue_write(const struct aoc_queue *q, const void *buf, uint16_t len)
{
	const struct aoc_ipc_message_header hdr = { .length = len };
	uint32_t tx = queue_tx(q);
	void __iomem *slot = q->data + (tx % q->slots) * q->size;

	if (tx - queue_rx(q) >= q->slots)
		return -EBUSY;
	if (len > q->size - sizeof(hdr))
		return -EMSGSIZE;
	memcpy_toio(slot, &hdr, sizeof(hdr));
	memcpy_toio(slot + sizeof(hdr), buf, len);
	queue_advance_tx(q, 1);
	return 0;
}

static int aoc_command(struct zumapro_aoc *aoc, uint16_t id, struct cmd_hdr *hdr, uint16_t size)
{
	uint8_t reply[MESSAGE_MAX];
	int len, ret;

	guard(mutex)(&aoc->cmd_lock);
	while (queue_read(&aoc->ctl_up, reply, sizeof(reply)) >= 0)
		;
	hdr->type = DATA_TYPE_CMD;
	hdr->cntr = aoc->cntr++;
	hdr->len = size;
	hdr->id = id;
	ret = queue_write(&aoc->ctl_down, hdr, size);
	if (!ret) {
		writel(AUDIO_OUTPUT_CONTROL_DOORBELL, aoc->mbox + MB_INTGR0);
		ret = read_poll_timeout(queue_read, len, len != -EAGAIN, CMD_POLL_US,
					CMD_TIMEOUT_US, false, &aoc->ctl_up, reply,
					sizeof(reply));
	}
	if (!ret && len < (int)sizeof(*hdr))
		ret = -EIO;
	if (ret)
		dev_err(aoc->dev, "command %u failed: %d\n", id, ret);
	return ret;
}

static int aoc_set_source(struct zumapro_aoc *aoc, bool on)
{
	struct cmd_audio_output_source cmd = { .source = SOURCE_PLAYBACK1, .on = on };

	return aoc_command(aoc, CMD_AUDIO_OUTPUT_SOURCE_ID, &cmd.parent, sizeof(cmd));
}

static int aoc_set_bind(struct zumapro_aoc *aoc, bool bind)
{
	struct cmd_audio_output_bind cmd = {
		.src = SOURCE_PLAYBACK1,
		.dst = SINK_SPEAKER,
		.bind = bind,
	};
	int ret;

	if (aoc->bound == bind)
		return 0;
	ret = aoc_command(aoc, CMD_AUDIO_OUTPUT_BIND2_ID, &cmd.parent, sizeof(cmd));
	if (!ret)
		aoc->bound = bind;
	return ret;
}

static int aoc_setup_endpoint(struct zumapro_aoc *aoc)
{
	struct cmd_audio_output_ep_setup setup = {
		.watermark = PLAYBACK_WATERMARK_DEFAULT,
		.chan = PLAYBACK_CHANNELS,
		.bits = WIDTH_16_BIT,
		.sr = SR_48KHZ,
		.format = FRMT_FIXED_POINT,
		.channel = SOURCE_PLAYBACK1,
		.wraparound = 1,
		.mode = ENTRYPOINT_MODE_PLAYBACK,
	};
	struct cmd_audio_output_ep_setup2 setup2 = {
		.channel = SOURCE_PLAYBACK1,
		.buffer_size = aoc->ring.size,
		.period_size = aoc->period_bytes,
		.mode = ENTRYPOINT_MODE_PLAYBACK,
	};
	int ret = aoc_command(aoc, CMD_AUDIO_OUTPUT_EP_SETUP_ID, &setup.parent, sizeof(setup));

	return ret ? ret : aoc_command(aoc, CMD_AUDIO_OUTPUT_EP_SETUP2_ID, &setup2.parent,
				       sizeof(setup2));
}

static void ring_reset(const struct aoc_queue *ring)
{
	memset_io(ring->data, 0, ring->size);
	queue_advance_tx(ring, ring->size - queue_wp(ring));
}

static int ring_wait_empty(const struct aoc_queue *ring)
{
	uint32_t rx;

	return read_poll_timeout(queue_rx, rx, rx == queue_tx(ring), CMD_POLL_US,
				 CMD_TIMEOUT_US, false, ring);
}

static void aoc_pcm_reset(struct zumapro_aoc *aoc, struct snd_pcm_substream *substream)
{
	aoc->ring_rx = queue_rx(&aoc->ring);
	aoc->ring_pos = queue_wp(&aoc->ring);
	aoc->period_rx = aoc->ring_rx;
	aoc->pcm = (struct snd_pcm_indirect) {
		.hw_buffer_size = aoc->ring.size,
		.hw_queue_size = aoc->ring.size - PLAYBACK_BLOCK_BYTES,
		.hw_data = aoc->ring_pos,
		.hw_io = aoc->ring_pos,
		.sw_buffer_size = snd_pcm_lib_buffer_bytes(substream),
	};
}

static int aoc_pcm_prepare(struct snd_soc_component *component,
			   struct snd_pcm_substream *substream)
{
	struct zumapro_aoc *aoc = snd_soc_component_get_drvdata(component);
	struct snd_pcm_runtime *runtime = substream->runtime;
	int ret = aoc_set_bind(aoc, false);

	if (ret)
		return ret;
	aoc->period_bytes = snd_pcm_lib_period_bytes(substream);
	aoc->poll_jiffies = max(1UL, msecs_to_jiffies(runtime->period_size * MSEC_PER_SEC /
						      runtime->rate) / 4);
	ring_reset(&aoc->ring);
	ret = aoc_setup_endpoint(aoc);
	if (!ret)
		ret = ring_wait_empty(&aoc->ring);
	if (ret)
		return ret;
	aoc_pcm_reset(aoc, substream);
	return aoc_set_bind(aoc, true);
}

static int aoc_pcm_start(struct zumapro_aoc *aoc, struct snd_pcm_substream *substream)
{
	int ret = aoc_set_source(aoc, true);

	if (ret)
		return ret;
	aoc->substream = substream;
	WRITE_ONCE(aoc->running, true);
	schedule_delayed_work(&aoc->period_work, aoc->poll_jiffies);
	return 0;
}

static int aoc_pcm_stop(struct zumapro_aoc *aoc)
{
	WRITE_ONCE(aoc->running, false);
	return aoc_set_source(aoc, false);
}

static int aoc_pcm_trigger(struct snd_soc_component *component,
			   struct snd_pcm_substream *substream, int cmd)
{
	struct zumapro_aoc *aoc = snd_soc_component_get_drvdata(component);

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
		return aoc_pcm_start(aoc, substream);
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
		return aoc_pcm_stop(aoc);
	default:
		return -EINVAL;
	}
}

static int aoc_pcm_sync_stop(struct snd_soc_component *component,
			     struct snd_pcm_substream *substream)
{
	struct zumapro_aoc *aoc = snd_soc_component_get_drvdata(component);

	cancel_delayed_work_sync(&aoc->period_work);
	return 0;
}

static int aoc_pcm_hw_free(struct snd_soc_component *component,
			   struct snd_pcm_substream *substream)
{
	return aoc_set_bind(snd_soc_component_get_drvdata(component), false);
}

static void aoc_pcm_period_work(struct work_struct *work)
{
	struct zumapro_aoc *aoc = container_of(to_delayed_work(work), struct zumapro_aoc,
					       period_work);
	uint32_t played = queue_rx(&aoc->ring) - aoc->period_rx;

	if (played >= aoc->period_bytes) {
		aoc->period_rx += rounddown(played, aoc->period_bytes);
		snd_pcm_period_elapsed(aoc->substream);
	}
	if (READ_ONCE(aoc->running))
		schedule_delayed_work(&aoc->period_work, aoc->poll_jiffies);
}

static void aoc_pcm_copy(struct snd_pcm_substream *substream, struct snd_pcm_indirect *rec,
			 size_t bytes)
{
	struct zumapro_aoc *aoc = container_of(rec, struct zumapro_aoc, pcm);

	memcpy_toio(aoc->ring.data + rec->hw_data,
		    substream->runtime->dma_area + rec->sw_data, bytes);
	queue_advance_tx(&aoc->ring, bytes);
}

static int aoc_pcm_ack(struct snd_soc_component *component, struct snd_pcm_substream *substream)
{
	struct zumapro_aoc *aoc = snd_soc_component_get_drvdata(component);

	return snd_pcm_indirect_playback_transfer(substream, &aoc->pcm, aoc_pcm_copy);
}

static snd_pcm_uframes_t aoc_pcm_pointer(struct snd_soc_component *component,
					 struct snd_pcm_substream *substream)
{
	struct zumapro_aoc *aoc = snd_soc_component_get_drvdata(component);
	uint32_t rx = queue_rx(&aoc->ring);

	aoc->ring_pos = (aoc->ring_pos + (rx - aoc->ring_rx)) % aoc->ring.size;
	aoc->ring_rx = rx;
	return snd_pcm_indirect_playback_pointer(substream, &aoc->pcm, aoc->ring_pos);
}

static const struct snd_pcm_hardware aoc_pcm_hardware = {
	.info = SNDRV_PCM_INFO_INTERLEAVED | SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_MMAP_VALID |
		SNDRV_PCM_INFO_BLOCK_TRANSFER | SNDRV_PCM_INFO_BATCH |
		SNDRV_PCM_INFO_SYNC_APPLPTR | SNDRV_PCM_INFO_NO_REWINDS,
	.period_bytes_min = PLAYBACK_PERIOD_BYTES_MIN,
	.period_bytes_max = PLAYBACK_PERIOD_BYTES_MAX,
	.periods_min = 2,
	.periods_max = PLAYBACK_PERIODS_MAX,
	.buffer_bytes_max = PLAYBACK_PERIOD_BYTES_MAX * PLAYBACK_PERIODS_MAX,
};

static int aoc_pcm_open(struct snd_soc_component *component, struct snd_pcm_substream *substream)
{
	snd_soc_set_runtime_hwparams(substream, &aoc_pcm_hardware);
	return snd_pcm_hw_constraint_integer(substream->runtime, SNDRV_PCM_HW_PARAM_PERIODS);
}

static int aoc_pcm_new(struct snd_soc_component *component, struct snd_soc_pcm_runtime *rtd)
{
	return snd_pcm_set_managed_buffer_all(rtd->pcm, SNDRV_DMA_TYPE_VMALLOC, NULL, 0, 0);
}

static const struct snd_soc_component_driver aoc_component = {
	.name = "zumapro-aoc",
	.open = aoc_pcm_open,
	.hw_free = aoc_pcm_hw_free,
	.prepare = aoc_pcm_prepare,
	.trigger = aoc_pcm_trigger,
	.sync_stop = aoc_pcm_sync_stop,
	.pointer = aoc_pcm_pointer,
	.ack = aoc_pcm_ack,
	.pcm_new = aoc_pcm_new,
};

static struct snd_soc_dai_driver aoc_dai = {
	.name = "audio_playback1",
	.playback = {
		.stream_name = "TDM_0_RX",
		.channels_min = PLAYBACK_CHANNELS,
		.channels_max = PLAYBACK_CHANNELS,
		.rates = SNDRV_PCM_RATE_48000,
		.rate_min = PLAYBACK_RATE,
		.rate_max = PLAYBACK_RATE,
		.formats = SNDRV_PCM_FMTBIT_S16_LE,
	},
};

static void __iomem *find_service(struct zumapro_aoc *aoc, const char *name)
{
	char service_name[AOC_SERVICE_NAME_LENGTH];
	struct aoc_control_block cb;
	uint32_t i;

	memcpy_fromio(&cb, aoc->ipc, sizeof(cb));
	if (cb.services > AOC_MAX_ENDPOINTS ||
	    cb.service_size < sizeof(struct aoc_ipc_service_header) ||
	    cb.services_offset + (uint64_t)cb.services * cb.service_size > aoc->ipc_size)
		return NULL;
	for (i = 0; i < cb.services; i++) {
		void __iomem *service = aoc->ipc + cb.services_offset + i * cb.service_size;

		memcpy_fromio(service_name, service, sizeof(service_name));
		if (!strncmp(service_name, name, sizeof(service_name)))
			return service;
	}
	return NULL;
}

static int open_queue(struct zumapro_aoc *aoc, struct aoc_queue *q, const char *name, int dir)
{
	void __iomem *service = find_service(aoc, name);
	uint32_t offset;

	if (!service)
		return dev_err_probe(aoc->dev, -ENODEV, "no service %s\n", name);
	q->region = service + offsetof(struct aoc_ipc_service_header, regions) +
		    dir * sizeof(struct aoc_ipc_memory_region);
	offset = queue_get(q, offsetof(struct aoc_ipc_memory_region, offset));
	q->size = queue_get(q, offsetof(struct aoc_ipc_memory_region, size));
	q->slots = queue_get(q, offsetof(struct aoc_ipc_memory_region, slots));
	if (!q->slots || q->size <= sizeof(struct aoc_ipc_message_header) ||
	    offset + (uint64_t)q->size * q->slots > aoc->ipc_size)
		return dev_err_probe(aoc->dev, -EINVAL, "bad layout for %s\n", name);
	q->data = aoc->ipc + offset;
	return 0;
}

static int open_services(struct zumapro_aoc *aoc)
{
	int ret = open_queue(aoc, &aoc->ctl_up, "audio_output_control", AOC_UP);

	if (!ret)
		ret = open_queue(aoc, &aoc->ctl_down, "audio_output_control", AOC_DOWN);
	if (!ret)
		ret = open_queue(aoc, &aoc->ring, "audio_playback1", AOC_DOWN);
	if (!ret && aoc->ring.size < 2 * PLAYBACK_PERIOD_BYTES_MAX)
		ret = dev_err_probe(aoc->dev, -EINVAL, "playback ring is %u bytes\n",
				    aoc->ring.size);
	return ret;
}

static int map_ipc(struct zumapro_aoc *aoc)
{
	struct resource res;
	int ret = of_reserved_mem_region_to_resource(aoc->dev->of_node, 0, &res);

	if (ret)
		return dev_err_probe(aoc->dev, ret, "no memory-region\n");
	if (resource_size(&res) <= AOC_IPC_OFFSET)
		return dev_err_probe(aoc->dev, -EINVAL, "carveout %pR is too small\n", &res);
	aoc->ipc_size = resource_size(&res) - AOC_IPC_OFFSET;
	aoc->ipc = devm_ioremap_wc(aoc->dev, res.start + AOC_IPC_OFFSET, aoc->ipc_size);
	return aoc->ipc ? 0 : -ENOMEM;
}

static int zumapro_aoc_probe(struct platform_device *pdev)
{
	struct zumapro_aoc *aoc = devm_kzalloc(&pdev->dev, sizeof(*aoc), GFP_KERNEL);
	int ret;

	if (!aoc)
		return -ENOMEM;
	aoc->dev = &pdev->dev;
	mutex_init(&aoc->cmd_lock);
	INIT_DELAYED_WORK(&aoc->period_work, aoc_pcm_period_work);
	platform_set_drvdata(pdev, aoc);

	aoc->mbox = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(aoc->mbox))
		return PTR_ERR(aoc->mbox);
	ret = map_ipc(aoc);
	if (ret)
		return ret;
	/* TODO(will): boot AoC from here instead of requiring aoc_boot.ko first */
	if (readl(aoc->ipc + offsetof(struct aoc_control_block, magic)) != AOC_MAGIC)
		return dev_err_probe(&pdev->dev, -EPROBE_DEFER, "AoC is not running\n");
	ret = open_services(aoc);
	if (ret)
		return ret;
	return devm_snd_soc_register_component(&pdev->dev, &aoc_component, &aoc_dai, 1);
}

static const struct of_device_id zumapro_aoc_of_match[] = {
	{ .compatible = "google,zumapro-aoc-audio" },
	{}
};
MODULE_DEVICE_TABLE(of, zumapro_aoc_of_match);

static struct platform_driver zumapro_aoc_driver = {
	.probe = zumapro_aoc_probe,
	.driver = {
		.name = "zumapro-aoc-audio",
		.of_match_table = zumapro_aoc_of_match,
	},
};
module_platform_driver(zumapro_aoc_driver);

MODULE_DESCRIPTION("Google zumapro AoC audio playback");
MODULE_LICENSE("GPL");
