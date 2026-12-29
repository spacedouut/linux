// SPDX-License-Identifier: GPL-2.0-only
// Oculus Quest 1 primary MI2S and external amplifier interlock

#include <dt-bindings/sound/qcom,q6afe.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/remoteproc/qcom_rproc.h>
#include <sound/jack.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include <sound/tlv.h>

#include "../codecs/cm7104.h"
#include "common.h"
#include "qdsp6/q6afe.h"

/* Neither board revision has a measured acoustic limit for this driver. */
static bool bench_output;
module_param(bench_output, bool, 0400);
MODULE_PARM_DESC(bench_output, "Permit explicit minimum-gain routes for off-head testing");

#define MONTEREY_RATE	48000
#define MONTEREY_JACK_RETRIES	3
#define MONTEREY_JACK_DEBOUNCE_MS	150

struct monterey {
	struct snd_soc_card card;
	struct snd_soc_component *codec;
	struct snd_soc_jack jack;
	struct gpio_desc *detect[2];
	struct gpio_desc *speaker;
	struct gpio_desc *headphone;
	int irq[2];
	atomic_t pending_edges;
	struct snd_ctl_elem_id route_id;
	struct snd_ctl_elem_id mic_id;
	struct snd_ctl_elem_id switch_id[CM7104_HEADPHONE + 1];
	struct snd_ctl_elem_id format_id[2];
	bool wide;
	bool clocked;
	int plugged;
	unsigned int jack_retries;
	struct delayed_work jack_work;
	struct delayed_work start_work;
	struct notifier_block ssr;
	void *notifier;
	struct mutex lock; /* stream state, mixer requests and both enables */
	unsigned int route;
	u8 mic_volume[2];
	bool mic;
	bool mic_array;
	bool playing;
	bool capturing;
	bool settled;
	bool blocked;
	bool adsp_down;
	u32 adsp_epoch;
};

/* Auto is a card policy. Only pass physical outputs to the codec. */
#define MONTEREY_AUTO	(CM7104_HEADPHONE + 1)

static int monterey_off(struct monterey *m)
{
	int ret, hp;

	ret = gpiod_set_value_cansleep(m->speaker, 0);
	hp = gpiod_set_value_cansleep(m->headphone, 0);
	return ret ?: hp;
}

static int monterey_detect(struct monterey *m)
{
	int left = gpiod_get_value_cansleep(m->detect[0]);
	int right = gpiod_get_value_cansleep(m->detect[1]);

	if (left < 0 || right < 0)
		return -EIO;
	/* Keep both bits for the interlock, even though ALSA reports one jack. */
	return left | (right << 1);
}

static bool monterey_allowed(struct monterey *m, unsigned int route)
{
	return bench_output && !m->blocked && m->plugged >= 0 &&
	       (route == MONTEREY_AUTO || !!m->plugged == (route == CM7104_HEADPHONE)) &&
	       monterey_detect(m) == m->plugged && !atomic_read(&m->pending_edges);
}

/* Index zero is the mic. The other switches select explicit outputs. */
static void monterey_switch_notify(struct monterey *m, unsigned int index)
{
	if (index <= CM7104_HEADPHONE && m->switch_id[index].numid)
		snd_ctl_notify(m->card.snd_card, SNDRV_CTL_EVENT_MASK_VALUE,
			       &m->switch_id[index]);
}

/* Report the selected UCM device even when Auto owns the route. */
static unsigned int monterey_selected(struct monterey *m)
{
	if (m->route != MONTEREY_AUTO)
		return m->route;
	if (m->plugged < 0)
		return CM7104_OFF;
	return m->plugged ? CM7104_HEADPHONE : CM7104_SPEAKER;
}

/* A second plug can clear the route without changing Headphone Jack. */
static void monterey_clear_route(struct monterey *m)
{
	if (m->route == CM7104_OFF)
		return;
	if (monterey_selected(m))
		monterey_switch_notify(m, monterey_selected(m));
	m->route = CM7104_OFF;
	snd_ctl_notify(m->card.snd_card, SNDRV_CTL_EVENT_MASK_VALUE, &m->route_id);
}

static void monterey_clear_mic(struct monterey *m)
{
	if (!m->mic)
		return;
	m->mic = false;
	monterey_switch_notify(m, 0);
	snd_ctl_notify(m->card.snd_card, SNDRV_CTL_EVENT_MASK_VALUE, &m->mic_id);
}

static int monterey_output(struct monterey *m)
{
	enum cm7104_output route;
	int ret;

	ret = monterey_off(m);
	if (ret)
		goto fail;
	if (!m->playing || !m->settled || !m->route ||
	    (m->route == MONTEREY_AUTO && m->plugged < 0)) {
		ret = cm7104_set_output(m->codec, CM7104_OFF);
		if (ret)
			monterey_clear_route(m);
		return ret;
	}
	route = monterey_selected(m);

	if (!monterey_allowed(m, route))
		goto changed;
	ret = cm7104_set_output(m->codec, route);
	if (ret)
		goto fail;

	/* The socket can change during the I2C sequence. */
	if (!monterey_allowed(m, route))
		goto changed;
	ret = gpiod_set_value_cansleep(route == CM7104_SPEAKER ?
				       m->speaker : m->headphone, 1);
	if (ret)
		goto fail;
	if (!atomic_read(&m->pending_edges))
		return 0;

changed:
	/* The queued IRQ thread will mute the codec and restart debounce. */
	if (m->route == MONTEREY_AUTO && atomic_read(&m->pending_edges) &&
	    !monterey_off(m))
		return 0;
	ret = -ENODEV;

fail:
	monterey_off(m);
	monterey_clear_route(m);
	cm7104_set_output(m->codec, CM7104_OFF);
	return ret;
}

static void monterey_start(struct work_struct *work)
{
	struct monterey *m = container_of(to_delayed_work(work), struct monterey, start_work);

	guard(mutex)(&m->lock);
	if (!m->playing || m->blocked || delayed_work_pending(&m->start_work))
		return;
	m->settled = true;
	if (m->route && monterey_output(m))
		dev_warn(m->card.dev, "Playback route unavailable, keeping amplifiers off\n");
}

static void monterey_jack(struct work_struct *work)
{
	struct monterey *m = container_of(to_delayed_work(work), struct monterey, jack_work);
	int plugged;

	scoped_guard(mutex, &m->lock) {
		if (m->blocked || atomic_read(&m->pending_edges) ||
		    delayed_work_pending(&m->jack_work))
			return;
		plugged = monterey_detect(m);
		/* An IRQ concurrent with the reads owns the next debounce. */
		if (atomic_read(&m->pending_edges) ||
		    delayed_work_pending(&m->jack_work))
			return;
		m->plugged = plugged;
		if (plugged < 0) {
			monterey_off(m);
			monterey_clear_route(m);
			cm7104_set_output(m->codec, CM7104_OFF);
			if (m->jack_retries++ < MONTEREY_JACK_RETRIES)
				mod_delayed_work(system_percpu_wq, &m->jack_work,
					msecs_to_jiffies(MONTEREY_JACK_DEBOUNCE_MS));
		} else if (m->route == MONTEREY_AUTO) {
			if (m->playing && m->settled)
				monterey_output(m);
			if (monterey_selected(m))
				monterey_switch_notify(m, monterey_selected(m));
		}
	}
	if (plugged >= 0)
		snd_soc_jack_report(&m->jack, plugged ? SND_JACK_HEADPHONE : 0,
				    SND_JACK_HEADPHONE);
}

static void monterey_rescan(struct monterey *m)
{
	/* Break before make, even when the combined jack stays asserted. */
	if (monterey_off(m) || m->route != MONTEREY_AUTO)
		monterey_clear_route(m);
	else if (monterey_selected(m))
		monterey_switch_notify(m, monterey_selected(m));
	m->plugged = -1;
	m->jack_retries = 0;
	mod_delayed_work(system_percpu_wq, &m->jack_work,
			 msecs_to_jiffies(MONTEREY_JACK_DEBOUNCE_MS));
}

static irqreturn_t monterey_irq(int irq, void *data)
{
	struct monterey *m = data;

	/* Bouncing contacts can coalesce multiple edges into one thread wake. */
	atomic_or(BIT(irq == m->irq[1]), &m->pending_edges);
	return IRQ_WAKE_THREAD;
}

static irqreturn_t monterey_edge(int irq, void *data)
{
	struct monterey *m = data;

	guard(mutex)(&m->lock);
	monterey_rescan(m);
	atomic_andnot(BIT(irq == m->irq[1]), &m->pending_edges);
	if (m->playing && cm7104_set_output(m->codec, CM7104_OFF))
		monterey_clear_route(m);
	return IRQ_HANDLED;
}

static void monterey_capture_fault(struct monterey *m)
{
	/* A failed mute may leave a live microphone. Require a full restart. */
	monterey_off(m);
	cm7104_power_off(m->codec);
	m->blocked = true;
	m->playing = false;
	m->capturing = false;
	monterey_clear_route(m);
	monterey_clear_mic(m);
}

static int monterey_capture(struct monterey *m, bool enable)
{
	int ret;

	ret = cm7104_set_capture(m->codec, enable, m->mic_array, m->mic_volume);
	if (ret)
		monterey_capture_fault(m);
	return ret;
}

static void monterey_stop(struct monterey *m)
{
	m->blocked = true;
	m->playing = false;
	m->settled = false;
	m->capturing = false;
	monterey_off(m);
	monterey_clear_route(m);
	monterey_clear_mic(m);
	if (m->codec && !monterey_capture(m, false))
		cm7104_set_output(m->codec, CM7104_OFF);
}

static int monterey_quiesce(struct snd_soc_card *card)
{
	struct monterey *m = snd_soc_card_get_drvdata(card);

	guard(mutex)(&m->lock);
	monterey_stop(m);
	return 0;
}

static int monterey_resume(struct snd_soc_card *card)
{
	struct monterey *m = snd_soc_card_get_drvdata(card);

	guard(mutex)(&m->lock);
	/* A system wake alone cannot recover an ADSP shutdown or failed codec boot. */
	monterey_rescan(m);
	if (m->adsp_down)
		return -EHOSTDOWN;
	m->blocked = false;
	return monterey_capture(m, false);
}

static int monterey_ssr(struct notifier_block *nb, unsigned long event, void *data)
{
	struct monterey *m = container_of(nb, struct monterey, ssr);

	if (event == QCOM_SSR_BEFORE_SHUTDOWN) {
		guard(mutex)(&m->lock);
		m->adsp_down = true;
		m->adsp_epoch++;
		monterey_stop(m);
	}
	return NOTIFY_OK;
}

/* A stopped DSP invalidates open PCMs even before ALSA removes its nodes. */
static ssize_t adsp_epoch_show(struct device *dev, struct device_attribute *attr,
			       char *buf)
{
	struct monterey *m = snd_soc_card_get_drvdata(dev_get_drvdata(dev));

	guard(mutex)(&m->lock);
	if (m->adsp_down)
		return -EHOSTDOWN;
	return sysfs_emit(buf, "%u\n", m->adsp_epoch);
}
static DEVICE_ATTR_RO(adsp_epoch);

static struct attribute *monterey_attrs[] = {
	&dev_attr_adsp_epoch.attr,
	NULL,
};
ATTRIBUTE_GROUPS(monterey);

static void monterey_link_exit(struct snd_soc_pcm_runtime *rtd)
{
	struct monterey *m = snd_soc_card_get_drvdata(rtd->card);
	int i;

	monterey_quiesce(rtd->card);
	/* The card has drained; the next binding must program its own clock. */
	scoped_guard(mutex, &m->lock)
		m->clocked = false;
	if (m->notifier)
		qcom_unregister_ssr_notifier(m->notifier, &m->ssr);
	m->notifier = NULL;
	for (i = 0; i < ARRAY_SIZE(m->irq); i++)
		if (m->irq[i] > 0)
			free_irq(m->irq[i], m);
	cancel_delayed_work_sync(&m->jack_work);
	cancel_delayed_work_sync(&m->start_work);
	m->codec = NULL;
}

static int monterey_link_init(struct snd_soc_pcm_runtime *rtd)
{
	struct monterey *m = snd_soc_card_get_drvdata(rtd->card);
	int i, ret;

	m->blocked = true;
	scoped_guard(mutex, &m->lock)
		m->adsp_down = false;
	atomic_set(&m->pending_edges, 0);
	memset(&m->jack, 0, sizeof(m->jack));
	memset(m->irq, 0, sizeof(m->irq));
	ret = snd_soc_card_jack_new(rtd->card, "Headphone Jack", SND_JACK_HEADPHONE,
				    &m->jack);
	if (ret)
		return ret;
	m->codec = snd_soc_rtd_to_codec(rtd, 0)->component;
	m->ssr.notifier_call = monterey_ssr;
	m->notifier = qcom_register_ssr_notifier("lpass", &m->ssr);
	if (IS_ERR(m->notifier)) {
		m->codec = NULL;
		return PTR_ERR(m->notifier);
	}

	for (i = 0; i < ARRAY_SIZE(m->irq); i++) {
		int irq = gpiod_to_irq(m->detect[i]);

		if (irq < 0) {
			ret = irq;
			goto fail;
		}
		m->irq[i] = irq;
		ret = request_threaded_irq(irq, monterey_irq, monterey_edge,
					   IRQF_ONESHOT | IRQF_TRIGGER_RISING |
					   IRQF_TRIGGER_FALLING, "monterey-jack", m);
		if (ret) {
			m->irq[i] = 0;
			goto fail;
		}
	}
	ret = monterey_resume(rtd->card);
	if (!ret)
		return 0;

fail:
	monterey_link_exit(rtd);
	return ret;
}

static const char * const outputs[] = { "Off", "Speaker", "Headphone", "Auto" };
static SOC_ENUM_SINGLE_EXT_DECL(output_enum, outputs);

static int route_get(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *val)
{
	struct monterey *m = snd_soc_card_get_drvdata(snd_kcontrol_chip(ctl));

	guard(mutex)(&m->lock);
	val->value.enumerated.item[0] = m->route;
	return 0;
}

static int monterey_set_route(struct monterey *m, unsigned int route, unsigned int source)
{
	unsigned int old = monterey_selected(m);
	int ret;

	if (route >= ARRAY_SIZE(outputs))
		return -EINVAL;
	if (route && !bench_output)
		return -EPERM;
	if (route && !monterey_allowed(m, route))
		return -ENODEV;
	if (m->route == route)
		return 0;
	m->route = route;
	ret = monterey_output(m);
	if (old && old != source)
		monterey_switch_notify(m, old);
	if (monterey_selected(m) && monterey_selected(m) != source)
		monterey_switch_notify(m, monterey_selected(m));
	return ret ?: 1;
}

static int route_put(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *val)
{
	struct monterey *m = snd_soc_card_get_drvdata(snd_kcontrol_chip(ctl));

	guard(mutex)(&m->lock);
	return monterey_set_route(m, val->value.enumerated.item[0], 0);
}

/* Meta DAC2 stereo steps, 0 through 87, in 0.75 dB increments. */
static const DECLARE_TLV_DB_SCALE(headphone_volume_tlv, -6525, 75, 0);

static int headphone_volume_get(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *val)
{
	struct monterey *m = snd_soc_card_get_drvdata(snd_kcontrol_chip(ctl));
	u8 volume[2];
	int ret;

	guard(mutex)(&m->lock);
	if (m->blocked || !m->codec)
		return -EHOSTDOWN;
	ret = cm7104_get_headphone_volume(m->codec, volume);
	if (ret) {
		monterey_stop(m);
		cm7104_power_off(m->codec);
		return ret;
	}
	val->value.integer.value[0] = volume[0];
	val->value.integer.value[1] = volume[1];
	return 0;
}

static int headphone_volume_put(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *val)
{
	struct monterey *m = snd_soc_card_get_drvdata(snd_kcontrol_chip(ctl));
	u8 volume[2], old[2];
	int i, ret, changed;

	for (i = 0; i < 2; i++) {
		if (val->value.integer.value[i] < 0 || val->value.integer.value[i] > 87)
			return -EINVAL;
		volume[i] = val->value.integer.value[i];
	}
	if ((volume[0] || volume[1]) &&
	    (!IS_ENABLED(CONFIG_SND_SOC_MONTEREY_UNQUALIFIED_AUDIO) || !bench_output))
		return -EPERM;

	guard(mutex)(&m->lock);
	if (m->blocked || !m->codec)
		return -EHOSTDOWN;
	ret = cm7104_get_headphone_volume(m->codec, old);
	if (ret)
		goto fail;
	changed = !!memcmp(old, volume, sizeof(old));
	/* Disconnect both amplifiers throughout the register transaction. */
	ret = monterey_off(m);
	if (ret)
		goto fail;
	ret = cm7104_set_headphone_volume(m->codec, volume);
	if (ret)
		goto fail;
	ret = monterey_output(m);
	if (ret)
		goto fail;
	return changed;
fail:
	monterey_stop(m);
	cm7104_power_off(m->codec);
	return ret;
}

static int speaker_volume_get(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *val)
{
	struct monterey *m = snd_soc_card_get_drvdata(snd_kcontrol_chip(ctl));
	u8 volume[2];
	int ret;

	guard(mutex)(&m->lock);
	if (m->blocked || !m->codec)
		return -EHOSTDOWN;
	ret = cm7104_get_speaker_volume(m->codec, volume);
	if (ret) {
		monterey_stop(m);
		cm7104_power_off(m->codec);
		return ret;
	}
	val->value.integer.value[0] = volume[0];
	val->value.integer.value[1] = volume[1];
	return 0;
}

static int speaker_volume_put(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *val)
{
	struct monterey *m = snd_soc_card_get_drvdata(snd_kcontrol_chip(ctl));
	u8 volume[2], old[2];
	int i, ret, changed;

	for (i = 0; i < 2; i++) {
		if (val->value.integer.value[i] < 0 || val->value.integer.value[i] > 31)
			return -EINVAL;
		volume[i] = val->value.integer.value[i];
	}
	if ((volume[0] || volume[1]) &&
	    (!IS_ENABLED(CONFIG_SND_SOC_MONTEREY_UNQUALIFIED_AUDIO) || !bench_output))
		return -EPERM;

	guard(mutex)(&m->lock);
	if (m->blocked || !m->codec)
		return -EHOSTDOWN;
	ret = cm7104_get_speaker_volume(m->codec, old);
	if (ret)
		goto fail;
	changed = !!memcmp(old, volume, sizeof(old));
	/* Disconnect both amplifiers throughout the register transaction. */
	ret = monterey_off(m);
	if (ret)
		goto fail;
	ret = cm7104_set_speaker_volume(m->codec, volume);
	if (ret)
		goto fail;
	ret = monterey_output(m);
	if (ret)
		goto fail;
	return changed;
fail:
	monterey_stop(m);
	cm7104_power_off(m->codec);
	return ret;
}

static const DECLARE_TLV_DB_SCALE(eq_band_tlv, -2000, 100, 0);
static const DECLARE_TLV_DB_SCALE(eq_pre_tlv, -1200, 100, 0);

static int eq_get(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *val)
{
	struct monterey *m = snd_soc_card_get_drvdata(snd_kcontrol_chip(ctl));
	struct soc_mixer_control *mc = (void *)ctl->private_value;
	u8 value;
	int ret;

	guard(mutex)(&m->lock);
	if (m->blocked || !m->codec)
		return -EHOSTDOWN;
	ret = cm7104_get_eq(m->codec, mc->shift, &value);
	if (!ret)
		val->value.integer.value[0] = value;
	return ret;
}

static int eq_put(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *val)
{
	struct monterey *m = snd_soc_card_get_drvdata(snd_kcontrol_chip(ctl));
	struct soc_mixer_control *mc = (void *)ctl->private_value;
	long value = val->value.integer.value[0];
	u8 old;
	int ret;

	if (value < 0 || value > mc->max)
		return -EINVAL;
	if ((mc->shift || value) && (!IS_ENABLED(CONFIG_SND_SOC_MONTEREY_UNQUALIFIED_AUDIO) || !bench_output))
		return -EPERM;
	guard(mutex)(&m->lock);
	if (m->blocked || !m->codec)
		return -EHOSTDOWN;
	ret = cm7104_get_eq(m->codec, mc->shift, &old);
	if (ret)
		goto fail;
	if (old == value)
		return 0;
	ret = monterey_off(m);
	if (ret)
		goto fail;
	ret = cm7104_set_eq(m->codec, mc->shift, value);
	if (ret)
		goto fail;
	ret = monterey_output(m);
	if (ret)
		goto fail;
	return 1;
fail:
	monterey_stop(m);
	cm7104_power_off(m->codec);
	return ret;
}

static const DECLARE_TLV_DB_SCALE(mic_volume_tlv, -1725, 75, 0);

static int mic_volume_get(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *val)
{
	struct monterey *m = snd_soc_card_get_drvdata(snd_kcontrol_chip(ctl));

	guard(mutex)(&m->lock);
	val->value.integer.value[0] = m->mic_volume[0];
	val->value.integer.value[1] = m->mic_volume[1];
	return 0;
}

static int mic_volume_put(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *val)
{
	struct monterey *m = snd_soc_card_get_drvdata(snd_kcontrol_chip(ctl));
	u8 volume[2];
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(volume); i++) {
		if (val->value.integer.value[i] < 0 || val->value.integer.value[i] > 31)
			return -EINVAL;
		volume[i] = val->value.integer.value[i];
	}

	guard(mutex)(&m->lock);
	if (m->blocked)
		return -EHOSTDOWN;
	if (!memcmp(volume, m->mic_volume, sizeof(volume)))
		return 0;

	ret = cm7104_set_mic_volume(m->codec, volume, m->capturing && m->mic);
	if (ret) {
		monterey_capture_fault(m);
		return ret;
	}
	memcpy(m->mic_volume, volume, sizeof(volume));
	return 1;
}

/*
 * Raw capture and DSP array processing are independent. Opening the PCM
 * must not enable the array when userspace supplies its own AEC.
 */
static int array_get(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *val)
{
	struct monterey *m = snd_soc_card_get_drvdata(snd_kcontrol_chip(ctl));

	guard(mutex)(&m->lock);
	val->value.integer.value[0] = m->mic_array;
	return 0;
}

static int array_put(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *val)
{
	struct monterey *m = snd_soc_card_get_drvdata(snd_kcontrol_chip(ctl));
	long enable = val->value.integer.value[0];
	int ret;

	if (enable < 0 || enable > 1)
		return -EINVAL;
	guard(mutex)(&m->lock);
	if (m->blocked || !m->codec)
		return -EHOSTDOWN;
	if (m->mic_array == enable)
		return 0;
	if (m->capturing && m->mic) {
		ret = cm7104_set_capture(m->codec, true, enable, m->mic_volume);
		if (ret) {
			monterey_capture_fault(m);
			return ret;
		}
	}
	m->mic_array = enable;
	return 1;
}

static int mic_get(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *val)
{
	struct monterey *m = snd_soc_card_get_drvdata(snd_kcontrol_chip(ctl));

	guard(mutex)(&m->lock);
	val->value.integer.value[0] = m->mic;
	return 0;
}

static int monterey_set_mic(struct monterey *m, bool enable)
{
	int ret;

	if (m->blocked)
		return -EHOSTDOWN;
	if (m->mic == enable)
		return 0;
	ret = monterey_capture(m, m->capturing && enable);
	if (!ret)
		m->mic = enable;
	return ret ?: 1;
}

static int mic_put(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *val)
{
	struct monterey *m = snd_soc_card_get_drvdata(snd_kcontrol_chip(ctl));
	int ret;

	guard(mutex)(&m->lock);
	ret = monterey_set_mic(m, val->value.integer.value[0]);
	if (ret > 0)
		monterey_switch_notify(m, 0);
	return ret;
}

static int switch_get(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *val)
{
	struct monterey *m = snd_soc_card_get_drvdata(snd_kcontrol_chip(ctl));
	unsigned int route = ctl->private_value;
	bool enabled;

	guard(mutex)(&m->lock);
	enabled = route ? monterey_selected(m) == route : m->mic;
	val->value.integer.value[0] = enabled;
	val->value.integer.value[1] = enabled;
	return 0;
}

/* The UCM switches are stereo, but each amplifier has one enable line. */
static int switch_put(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *val)
{
	struct monterey *m = snd_soc_card_get_drvdata(snd_kcontrol_chip(ctl));
	unsigned int route = ctl->private_value;
	long enable = val->value.integer.value[0];
	int ret;

	if (enable < 0 || enable > 1 || enable != val->value.integer.value[1])
		return -EINVAL;

	guard(mutex)(&m->lock);
	if (!route) {
		ret = monterey_set_mic(m, enable);
	} else {
		/* Disabling an unrelated manual output must not drop its peer. */
		if (!enable && monterey_selected(m) != route && m->plugged >= 0)
			return 0;
		ret = monterey_set_route(m, enable ? route : CM7104_OFF, route);
	}
	if (ret > 0)
		snd_ctl_notify(m->card.snd_card, SNDRV_CTL_EVENT_MASK_VALUE,
			       route ? &m->route_id : &m->mic_id);
	return ret;
}

#define MONTEREY_SWITCH(label, output) {				\
	.iface = SNDRV_CTL_ELEM_IFACE_MIXER, .name = label,		\
	.info = snd_ctl_boolean_stereo_info, .private_value = output,	\
	.get = switch_get, .put = switch_put,				\
}

/*
 * The SteamOS UCM verb uses the downstream name S24_3LE. There is no
 * packed PCM buffer on this link. AFE uses 24 data bits in 32-bit slots.
 */
static const char * const mi2s_formats[] = { "S16_LE", "S24_3LE" };
static const char * const mi2s_channels[] = { "Two" };
static SOC_ENUM_SINGLE_EXT_DECL(format_enum, mi2s_formats);
static SOC_ENUM_SINGLE_EXT_DECL(channels_enum, mi2s_channels);

static int format_get(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *val)
{
	struct monterey *m = snd_soc_card_get_drvdata(snd_kcontrol_chip(ctl));

	guard(mutex)(&m->lock);
	val->value.enumerated.item[0] = m->wide;
	return 0;
}

static int format_put(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *val)
{
	struct monterey *m = snd_soc_card_get_drvdata(snd_kcontrol_chip(ctl));
	unsigned int wide = val->value.enumerated.item[0];
	unsigned int peer = ctl->id.numid == m->format_id[0].numid ? 1 : 0;

	guard(mutex)(&m->lock);
	if (wide >= ARRAY_SIZE(mi2s_formats))
		return -EINVAL;
	if (wide == m->wide)
		return 0;
	if (m->clocked)
		return -EBUSY;

	m->wide = wide;
	snd_ctl_notify(m->card.snd_card, SNDRV_CTL_EVENT_MASK_VALUE, &m->format_id[peer]);
	return 1;
}

/* AIF1 is always stereo. The front end can still request mono capture. */
static int channels_get(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *val)
{
	val->value.enumerated.item[0] = 0;
	return 0;
}

static int channels_put(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *val)
{
	return val->value.enumerated.item[0] ? -EINVAL : 0;
}

static const struct snd_kcontrol_new monterey_controls[] = {
	SOC_ENUM_EXT("Playback Route", output_enum, route_get, route_put),
	SOC_SINGLE_BOOL_EXT("Mic Capture Switch", 0, mic_get, mic_put),
	MONTEREY_SWITCH("Mic Switch", 0),
	MONTEREY_SWITCH("Speaker Switch", CM7104_SPEAKER),
	MONTEREY_SWITCH("Headphone Switch", CM7104_HEADPHONE),
	SOC_ENUM_EXT("PRIM_MI2S_RX Format", format_enum, format_get, format_put),
	SOC_ENUM_EXT("PRIM_MI2S_TX Format", format_enum, format_get, format_put),
	SOC_ENUM_EXT("PRIM_MI2S_RX Channels", channels_enum, channels_get, channels_put),
	SOC_ENUM_EXT("PRIM_MI2S_TX Channels", channels_enum, channels_get, channels_put),
	SOC_DOUBLE_EXT_TLV("Headphone Volume", SND_SOC_NOPM, 9, 1, 87, 0,
			   headphone_volume_get, headphone_volume_put, headphone_volume_tlv),
	SOC_DOUBLE_EXT_TLV("Speaker Volume", SND_SOC_NOPM, 9, 1, 31, 0,
			   speaker_volume_get, speaker_volume_put, mic_volume_tlv),
	SOC_DOUBLE_EXT_TLV("MIC Volume", SND_SOC_NOPM, 9, 1, 31, 0,
			   mic_volume_get, mic_volume_put, mic_volume_tlv),
	SOC_SINGLE_BOOL_EXT("Mic Array Switch", 0, array_get, array_put),
	SOC_SINGLE_EXT("EQ Switch", SND_SOC_NOPM, 0, 1, 0, eq_get, eq_put),
	SOC_SINGLE_EXT_TLV("EQ Pre Gain", SND_SOC_NOPM, 1, 12, 0, eq_get, eq_put, eq_pre_tlv),
	SOC_SINGLE_EXT_TLV("EQ Band 0", SND_SOC_NOPM, 2, 40, 0, eq_get, eq_put, eq_band_tlv),
	SOC_SINGLE_EXT_TLV("EQ Band 1", SND_SOC_NOPM, 3, 40, 0, eq_get, eq_put, eq_band_tlv),
	SOC_SINGLE_EXT_TLV("EQ Band 2", SND_SOC_NOPM, 4, 40, 0, eq_get, eq_put, eq_band_tlv),
	SOC_SINGLE_EXT_TLV("EQ Band 3", SND_SOC_NOPM, 5, 40, 0, eq_get, eq_put, eq_band_tlv),
	SOC_SINGLE_EXT_TLV("EQ Band 4", SND_SOC_NOPM, 6, 40, 0, eq_get, eq_put, eq_band_tlv),
	SOC_SINGLE_EXT_TLV("EQ Band 5", SND_SOC_NOPM, 7, 40, 0, eq_get, eq_put, eq_band_tlv),
	SOC_SINGLE_EXT_TLV("EQ Band 6", SND_SOC_NOPM, 8, 40, 0, eq_get, eq_put, eq_band_tlv),
	SOC_SINGLE_EXT_TLV("EQ Band 7", SND_SOC_NOPM, 9, 40, 0, eq_get, eq_put, eq_band_tlv),
	SOC_SINGLE_EXT_TLV("EQ Band 8", SND_SOC_NOPM, 10, 40, 0, eq_get, eq_put, eq_band_tlv),
	SOC_SINGLE_EXT_TLV("EQ Band 9", SND_SOC_NOPM, 11, 40, 0, eq_get, eq_put, eq_band_tlv),
	SOC_SINGLE_EXT_TLV("EQ Band 10", SND_SOC_NOPM, 12, 40, 0, eq_get, eq_put, eq_band_tlv),
	SOC_SINGLE_EXT_TLV("EQ Band 11", SND_SOC_NOPM, 13, 40, 0, eq_get, eq_put, eq_band_tlv),
	SOC_SINGLE_EXT_TLV("EQ Band 12", SND_SOC_NOPM, 14, 40, 0, eq_get, eq_put, eq_band_tlv),
	SOC_SINGLE_EXT_TLV("EQ Band 13", SND_SOC_NOPM, 15, 40, 0, eq_get, eq_put, eq_band_tlv),
	SOC_SINGLE_EXT_TLV("EQ Band 14", SND_SOC_NOPM, 16, 40, 0, eq_get, eq_put, eq_band_tlv),
	SOC_SINGLE_EXT_TLV("EQ Band 15", SND_SOC_NOPM, 17, 40, 0, eq_get, eq_put, eq_band_tlv),
	SOC_SINGLE_EXT_TLV("EQ Band 16", SND_SOC_NOPM, 18, 40, 0, eq_get, eq_put, eq_band_tlv),
	SOC_SINGLE_EXT_TLV("EQ Band 17", SND_SOC_NOPM, 19, 40, 0, eq_get, eq_put, eq_band_tlv),
	SOC_SINGLE_EXT_TLV("EQ Band 18", SND_SOC_NOPM, 20, 40, 0, eq_get, eq_put, eq_band_tlv),
	SOC_SINGLE_EXT_TLV("EQ Band 19", SND_SOC_NOPM, 21, 40, 0, eq_get, eq_put, eq_band_tlv),
};

/* Either spelling can be the first one written. Cache IDs after registration. */
static int monterey_late_probe(struct snd_soc_card *card)
{
	struct monterey *m = snd_soc_card_get_drvdata(card);
	struct snd_ctl_elem_id *ids[] = {
		&m->route_id, &m->mic_id, &m->switch_id[0],
		&m->switch_id[CM7104_SPEAKER], &m->switch_id[CM7104_HEADPHONE],
		&m->format_id[0], &m->format_id[1],
	};
	struct snd_kcontrol *ctl;
	int i;

	for (i = 0; i < ARRAY_SIZE(ids); i++) {
		ctl = snd_soc_card_get_kcontrol(card, monterey_controls[i].name);
		if (!ctl)
			return -ENOENT;
		*ids[i] = ctl->id;
	}
	return 0;
}

static int monterey_trigger(struct snd_pcm_substream *substream, int cmd)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct monterey *m = snd_soc_card_get_drvdata(rtd->card);
	bool run;

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
	case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
		run = true;
		break;
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
	case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
		run = false;
		break;
	default:
		return -EINVAL;
	}

	guard(mutex)(&m->lock);
	if (m->blocked)
		return run ? -EHOSTDOWN : 0;
	if (substream->stream == SNDRV_PCM_STREAM_CAPTURE) {
		int ret = monterey_capture(m, run && m->mic);

		m->capturing = run && !ret;
		return ret;
	}

	m->playing = run;
	m->settled = false;
	if (!run) {
		cancel_delayed_work(&m->start_work);
		return monterey_output(m);
	}
	mod_delayed_work(system_percpu_wq, &m->start_work, msecs_to_jiffies(50));
	return 0;
}

static int monterey_startup(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu = snd_soc_rtd_to_cpu(rtd, 0);
	struct monterey *m = snd_soc_card_get_drvdata(rtd->card);
	unsigned int bclk;
	int ret;

	guard(mutex)(&m->lock);
	if (m->blocked)
		return -EHOSTDOWN;

	ret = snd_soc_dai_set_fmt(cpu, SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_BP_FP);
	if (ret || snd_soc_dai_active(snd_soc_rtd_to_codec(rtd, 0)))
		return ret;
	ret = cm7104_set_aif1_width(m->codec, m->wide);
	if (ret)
		return ret;

	bclk = MONTEREY_RATE * 2 * (m->wide ? 32 : 16);
	ret = snd_soc_dai_set_sysclk(cpu, Q6AFE_LPASS_CLK_ID_PRI_MI2S_IBIT,
				     bclk, SND_SOC_CLOCK_OUT);
	if (!ret)
		m->clocked = true;
	return ret;
}

static void monterey_shutdown(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct monterey *m = snd_soc_card_get_drvdata(rtd->card);

	monterey_trigger(substream, SNDRV_PCM_TRIGGER_STOP);
	/* Both directions use the same codec DAI and bit clock. */
	if (snd_soc_dai_active(snd_soc_rtd_to_codec(rtd, 0)))
		return;

	guard(mutex)(&m->lock);
	if (!snd_soc_dai_set_sysclk(snd_soc_rtd_to_cpu(rtd, 0),
				    Q6AFE_LPASS_CLK_ID_PRI_MI2S_IBIT, 0, SND_SOC_CLOCK_OUT))
		m->clocked = false;
}

static int monterey_fixup(struct snd_soc_pcm_runtime *rtd, struct snd_pcm_hw_params *params)
{
	struct snd_interval *channels = hw_param_interval(params, SNDRV_PCM_HW_PARAM_CHANNELS);
	struct snd_interval *rate = hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE);
	struct monterey *m = snd_soc_card_get_drvdata(rtd->card);

	guard(mutex)(&m->lock);
	channels->min = channels->max = 2;
	rate->min = rate->max = MONTEREY_RATE;
	/* Drop the front-end S16 bit before selecting the shared bus width. */
	snd_mask_none(hw_param_mask(params, SNDRV_PCM_HW_PARAM_FORMAT));
	params_set_format(params, m->wide ? SNDRV_PCM_FORMAT_S24_LE : SNDRV_PCM_FORMAT_S16_LE);
	return 0;
}

static const struct snd_soc_ops monterey_ops = {
	.startup = monterey_startup,
	.shutdown = monterey_shutdown,
	.trigger = monterey_trigger,
};

static int monterey_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct snd_soc_dai_link *link;
	struct monterey *m;
	bool found = false;
	int i, ret;

	m = devm_kzalloc(dev, sizeof(*m), GFP_KERNEL);
	if (!m)
		return -ENOMEM;
	mutex_init(&m->lock);
	INIT_DELAYED_WORK(&m->jack_work, monterey_jack);
	INIT_DELAYED_WORK(&m->start_work, monterey_start);
	m->speaker = devm_gpiod_get(dev, "speaker", GPIOD_OUT_LOW);
	if (IS_ERR(m->speaker))
		return PTR_ERR(m->speaker);
	m->headphone = devm_gpiod_get(dev, "headphone", GPIOD_OUT_LOW);
	if (IS_ERR(m->headphone))
		return PTR_ERR(m->headphone);
	for (i = 0; i < ARRAY_SIZE(m->detect); i++) {
		m->detect[i] = devm_gpiod_get_index(dev, "hp-det", i, GPIOD_IN);
		if (IS_ERR(m->detect[i]))
			return PTR_ERR(m->detect[i]);
	}

	m->card.owner = THIS_MODULE;
	m->card.dev = dev;
	m->card.driver_name = "Monterey";
	m->card.controls = monterey_controls;
	m->card.num_controls = ARRAY_SIZE(monterey_controls);
	m->card.late_probe = monterey_late_probe;
	m->card.suspend_pre = monterey_quiesce;
	m->card.resume_post = monterey_resume;
	snd_soc_card_set_drvdata(&m->card, m);
	ret = qcom_snd_parse_of(&m->card);
	if (ret)
		return ret;
	for_each_card_prelinks(&m->card, i, link) {
		link->ignore_suspend = 0;
		if (!link->no_pcm)
			continue;
		link->be_hw_params_fixup = monterey_fixup;
		link->ops = &monterey_ops;
		if (link->id == PRIMARY_MI2S_RX) {
			if (found)
				return -EINVAL;
			found = true;
			link->init = monterey_link_init;
			link->exit = monterey_link_exit;
		}
	}
	if (!found)
		return -EINVAL;

	return devm_snd_soc_register_card(dev, &m->card);
}

static void monterey_poweroff(struct platform_device *pdev)
{
	monterey_quiesce(platform_get_drvdata(pdev));
}

static const struct of_device_id monterey_match[] = {
	{ .compatible = "oculus,monterey-sound" },
	{}
};
MODULE_DEVICE_TABLE(of, monterey_match);

static struct platform_driver monterey_driver = {
	.driver = {
		.name = "monterey-sound",
		.pm = &snd_soc_pm_ops,
		.dev_groups = monterey_groups,
		.of_match_table = monterey_match,
	},
	.probe = monterey_probe,
	.shutdown = monterey_poweroff,
};
module_platform_driver(monterey_driver);

MODULE_DESCRIPTION("Oculus Quest 1 sound card");
MODULE_LICENSE("GPL");
