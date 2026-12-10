// SPDX-License-Identifier: GPL-2.0
/*
 * PICO OS's audio calibration on mainline's q6 drivers (docs/userspace.md#audio).
 *
 * PICO's audio HAL hands the ADSP its custom topologies once, and for each stream the device
 * (ADM) topology of the stream's path and the path's processing and volume parameters, all from
 * its calibration database (ACDB); the stock kernel registers the topologies with the ADSP core,
 * opens the path's COPP with its topology and sends the parameters after the open. Here they come
 * from one file that pico4-audiocal builds from the same database: the topologies are registered
 * when the ADM service comes up, q6routing opens a path with its topology and hands its
 * parameters on after the open. A path without calibration keeps mainline's null topology.
 *
 * PICO OS's HAL also sends the speakers' SAMI effect chain the playback volume in dB whenever it
 * changes (audio_hw_send_gain_to_sami): the control "SAMI Volume" takes it, -96 to 0, and sends it
 * to the speakers' open COPP as the HAL does, the value as three characters ("%03d") in parameter
 * 0x11111802 of module 0x11111800. While no speaker path is open nothing is sent; the next open
 * gets the last value after its calibration. The chain's loudness EQ follows it.
 *
 * The file (little endian): "P4AC", version 2, the topologies' size, the number of paths; the
 * topologies as the database holds them; per path its AFE port id (u16), ADM path (u16), ADM
 * topology, AFE topology, parameter size and parameters (ADM set-parameter v3 entries, as the
 * database packs them), each part padded to 4 bytes.
 */
#include <linux/dma-mapping.h>
#include <linux/firmware.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/sizes.h>
#include <linux/unaligned.h>
#include <sound/control.h>
#include <sound/soc.h>
#include "q6adm.h"
#include "q6afe.h"
#include "q6calibration-pico4.h"
#include "q6core.h"

#define CAL_FIRMWARE	"qcom/sm8250/pico4/audio-calibration.bin"
#define CAL_MAGIC	0x43413450	/* "P4AC" */
#define CAL_VERSION	2
#define CAL_MAX_PATHS	8
#define SID_MASK	0xf

/* PICO's SAMI effect chain, its topology on the speakers and its volume parameter. */
#define SAMI_TOPOLOGY	0x20000001
#define SAMI_MODULE	0x11111800
#define SAMI_VOLUME	0x11111802
#define SAMI_VOLUME_MIN	-96
#define SAMI_VOLUME_MAX	0

struct q6cal_path {
	u16 afe_port;
	u16 path;
	u32 topology;
	u32 afe_topology;
	u32 size;
	const u8 *params;
};

struct q6cal {
	const struct firmware *fw;
	const u8 *topologies;
	u32 topologies_size;
	u32 map_handle;
	int npaths;
	struct q6cal_path paths[CAL_MAX_PATHS];
};

/* The speakers' SAMI COPP while it is open, and the volume the chain last got. */
struct q6cal_sami {
	struct device *dev;
	struct q6copp *copp;
	int users;
	int volume;
	bool volume_set;
};

static DEFINE_MUTEX(q6cal_lock);
static struct q6cal *q6cal;
static struct q6cal_sami sami = { .volume = SAMI_VOLUME_MAX };

static int q6cal_parse(struct q6cal *cal, const u8 *d, size_t n)
{
	size_t off = 16;
	u32 npaths;
	int i;

	if (n < off || get_unaligned_le32(d) != CAL_MAGIC || get_unaligned_le32(d + 4) != CAL_VERSION)
		return -EINVAL;
	cal->topologies_size = get_unaligned_le32(d + 8);
	npaths = get_unaligned_le32(d + 12);
	if (npaths > CAL_MAX_PATHS || cal->topologies_size > n - off)
		return -EINVAL;
	cal->topologies = d + off;
	off += ALIGN(cal->topologies_size, 4);

	for (i = 0; i < npaths; i++) {
		struct q6cal_path *p = &cal->paths[i];

		if (off > n || n - off < 16)
			return -EINVAL;
		p->afe_port = get_unaligned_le16(d + off);
		p->path = get_unaligned_le16(d + off + 2);
		p->topology = get_unaligned_le32(d + off + 4);
		p->afe_topology = get_unaligned_le32(d + off + 8);
		p->size = get_unaligned_le32(d + off + 12);
		off += 16;
		if (p->size > n - off)
			return -EINVAL;
		p->params = d + off;
		off += ALIGN(p->size, 4);
	}
	cal->npaths = npaths;

	return 0;
}

static const struct q6cal_path *q6cal_find(int afe_port, int path)
{
	int i;

	if (!q6cal)
		return NULL;
	for (i = 0; i < q6cal->npaths; i++)
		if (q6cal->paths[i].afe_port == afe_port && q6cal->paths[i].path == path)
			return &q6cal->paths[i];

	return NULL;
}

/**
 * q6calibration_topology() - the ADM topology PICO OS opens a path with
 * @afe_port: AFE port id of the path's backend
 * @path: ADM_PATH_PLAYBACK or ADM_PATH_LIVE_REC
 *
 * Return: the topology id, or -ENOENT for a path without calibration.
 */
int q6calibration_topology(int afe_port, int path)
{
	const struct q6cal_path *p;
	int topology;

	mutex_lock(&q6cal_lock);
	p = q6cal_find(afe_port, path);
	topology = p ? p->topology : -ENOENT;
	mutex_unlock(&q6cal_lock);

	return topology;
}
EXPORT_SYMBOL_GPL(q6calibration_topology);

/* Send the SAMI chain its volume, as PICO OS's HAL formats it. Called with q6cal_lock held. */
static int q6cal_send_sami_volume(void)
{
	struct {
		__le32 module;
		__le16 instance;
		__le16 reserved;
		__le32 param;
		__le32 size;
		char value[4];
	} __packed msg = {
		.module = cpu_to_le32(SAMI_MODULE),
		.param = cpu_to_le32(SAMI_VOLUME),
		.size = cpu_to_le32(sizeof(msg.value)),
	};

	snprintf(msg.value, sizeof(msg.value), "%0*d", 3, sami.volume);

	return q6adm_set_pp_params(sami.dev, sami.copp, &msg, sizeof(msg));
}

/**
 * q6calibration_apply() - send a path's parameters to the COPP just opened for it
 * @dev: the ADM child device the COPP was opened through
 * @copp: the COPP
 * @afe_port: AFE port id of the path's backend
 * @path: ADM_PATH_PLAYBACK or ADM_PATH_LIVE_REC
 */
void q6calibration_apply(struct device *dev, struct q6copp *copp, int afe_port, int path)
{
	const struct q6cal_path *p;
	int ret;

	mutex_lock(&q6cal_lock);
	p = q6cal_find(afe_port, path);
	if (p && p->size) {
		ret = q6adm_set_pp_params(dev, copp, p->params, p->size);
		if (ret)
			dev_err(dev, "calibration of port 0x%x not taken: %d\n", afe_port, ret);
	}
	if (p && path == ADM_PATH_PLAYBACK && p->topology == SAMI_TOPOLOGY &&
	    (!sami.copp || sami.copp == copp)) {
		sami.dev = dev;
		sami.copp = copp;
		sami.users++;
		if (sami.volume_set) {
			ret = q6cal_send_sami_volume();
			if (ret)
				dev_err(dev, "SAMI volume not taken: %d\n", ret);
		}
	}
	mutex_unlock(&q6cal_lock);
}
EXPORT_SYMBOL_GPL(q6calibration_apply);

/**
 * q6calibration_release() - a COPP is about to be closed
 * @copp: the COPP
 *
 * Nothing is sent to it from now on.
 */
void q6calibration_release(struct q6copp *copp)
{
	mutex_lock(&q6cal_lock);
	if (sami.copp == copp && !--sami.users)
		sami.copp = NULL;
	mutex_unlock(&q6cal_lock);
}
EXPORT_SYMBOL_GPL(q6calibration_release);

static int q6cal_sami_volume_info(struct snd_kcontrol *kcontrol, struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = SAMI_VOLUME_MIN;
	uinfo->value.integer.max = SAMI_VOLUME_MAX;

	return 0;
}

static int q6cal_sami_volume_get(struct snd_kcontrol *kcontrol, struct snd_ctl_elem_value *ucontrol)
{
	mutex_lock(&q6cal_lock);
	ucontrol->value.integer.value[0] = sami.volume;
	mutex_unlock(&q6cal_lock);

	return 0;
}

static int q6cal_sami_volume_put(struct snd_kcontrol *kcontrol, struct snd_ctl_elem_value *ucontrol)
{
	long volume = ucontrol->value.integer.value[0];
	int changed, ret = 0;

	if (volume < SAMI_VOLUME_MIN || volume > SAMI_VOLUME_MAX)
		return -EINVAL;

	mutex_lock(&q6cal_lock);
	changed = !sami.volume_set || sami.volume != volume;
	sami.volume = volume;
	sami.volume_set = true;
	if (changed && sami.copp)
		ret = q6cal_send_sami_volume();
	mutex_unlock(&q6cal_lock);

	return ret ? ret : changed;
}

static const struct snd_kcontrol_new q6cal_controls[] = {
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "SAMI Volume",
		.info = q6cal_sami_volume_info,
		.get = q6cal_sami_volume_get,
		.put = q6cal_sami_volume_put,
	},
};

/**
 * q6calibration_add_controls() - add the calibration's controls to the routing component
 * @component: q6routing's component
 *
 * Return: 0, or a negative error.
 */
int q6calibration_add_controls(struct snd_soc_component *component)
{
	return snd_soc_add_component_controls(component, q6cal_controls, ARRAY_SIZE(q6cal_controls));
}
EXPORT_SYMBOL_GPL(q6calibration_add_controls);

static int q6cal_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct of_phandle_args args;
	dma_addr_t dma;
	struct q6cal *cal;
	u64 dsp_addr;
	size_t len;
	void *buf;
	int ret, i;

	cal = devm_kzalloc(dev, sizeof(*cal), GFP_KERNEL);
	if (!cal)
		return -ENOMEM;

	/* The ADSP reaches the buffer through the audio SMMU stream, as q6asm-dai's. */
	ret = of_parse_phandle_with_fixed_args(dev->of_node, "iommus", 1, 0, &args);
	if (ret)
		return dev_err_probe(dev, ret, "no audio SMMU stream\n");
	of_node_put(args.np);

	ret = request_firmware(&cal->fw, CAL_FIRMWARE, dev);
	if (ret)
		return dev_err_probe(dev, ret, "no %s\n", CAL_FIRMWARE);
	ret = q6cal_parse(cal, cal->fw->data, cal->fw->size);
	if (ret) {
		dev_err(dev, "%s is malformed\n", CAL_FIRMWARE);
		goto err_fw;
	}

	if (cal->topologies_size) {
		len = ALIGN(cal->topologies_size, SZ_4K);
		buf = dmam_alloc_coherent(dev, len, &dma, GFP_KERNEL);
		if (!buf) {
			ret = -ENOMEM;
			goto err_fw;
		}
		memcpy(buf, cal->topologies, cal->topologies_size);
		dsp_addr = dma | ((u64)(args.args[0] & SID_MASK) << 32);

		ret = q6core_map_memory(dsp_addr, len, &cal->map_handle);
		if (ret) {
			dev_err(dev, "ADSP did not map the topologies: %d\n", ret);
			goto err_fw;
		}
		ret = q6core_register_topologies(dsp_addr, cal->map_handle, cal->topologies_size);
		if (ret) {
			dev_err(dev, "ADSP did not take the custom topologies: %d\n", ret);
			goto err_unmap;
		}
	}

	for (i = 0; i < cal->npaths; i++)
		q6afe_set_port_topology(cal->paths[i].afe_port, cal->paths[i].afe_topology);

	platform_set_drvdata(pdev, cal);
	mutex_lock(&q6cal_lock);
	q6cal = cal;
	mutex_unlock(&q6cal_lock);
	dev_info(dev, "PICO OS's calibration: %d paths, %u bytes of custom topologies\n",
		 cal->npaths, cal->topologies_size);

	return 0;

err_unmap:
	q6core_unmap_memory(cal->map_handle);
err_fw:
	release_firmware(cal->fw);
	return ret;
}

static void q6cal_remove(struct platform_device *pdev)
{
	struct q6cal *cal = platform_get_drvdata(pdev);
	int i;

	for (i = 0; i < cal->npaths; i++)
		q6afe_set_port_topology(cal->paths[i].afe_port, 0);

	mutex_lock(&q6cal_lock);
	q6cal = NULL;
	sami.copp = NULL;
	sami.users = 0;
	mutex_unlock(&q6cal_lock);
	/* Gone with the ADSP when it restarts; the new instance registers them again. */
	if (cal->map_handle)
		q6core_unmap_memory(cal->map_handle);
	release_firmware(cal->fw);
}

static const struct of_device_id q6cal_of_match[] = {
	{ .compatible = "pico,phoenix-q6-calibration" },
	{}
};
MODULE_DEVICE_TABLE(of, q6cal_of_match);

static struct platform_driver q6cal_driver = {
	.probe = q6cal_probe,
	.remove = q6cal_remove,
	.driver = {
		.name = "pico4-q6-calibration",
		.of_match_table = q6cal_of_match,
	},
};
module_platform_driver(q6cal_driver);

MODULE_DESCRIPTION("PICO OS's audio calibration for the PICO 4 on the q6 drivers");
MODULE_LICENSE("GPL");
MODULE_FIRMWARE(CAL_FIRMWARE);
