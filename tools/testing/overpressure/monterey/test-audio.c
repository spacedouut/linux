// SPDX-License-Identifier: GPL-2.0-only
// Standalone ALSA test for the PVT audio RAM image. Keep the headset off your head.
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <sound/asound.h>

#define RATE 48000
#define PERIOD 960
#define ROUTE "PRI_MI2S_RX Audio Mixer MultiMedia1"
#define MIC_ROUTE "MultiMedia2 Mixer PRI_MI2S_TX"

static int control(int fd, const char *name, int value)
{
	struct snd_ctl_elem_value elem = { .id.iface = SNDRV_CTL_ELEM_IFACE_MIXER };

	snprintf((char *)elem.id.name, sizeof(elem.id.name), "%s", name);
	elem.value.integer.value[0] = value;
	elem.value.integer.value[1] = value;
	if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &elem) < 0) {
		perror(name);
		return -1;
	}
	return 0;
}

static void exact(struct snd_pcm_hw_params *p, int param, unsigned int value)
{
	struct snd_interval *i = &p->intervals[param - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];

	i->min = value;
	i->max = value;
	i->integer = 1;
}

static int configure(int fd)
{
	struct snd_pcm_hw_params p = { .rmask = UINT_MAX };
	unsigned int i;

	for (i = SNDRV_PCM_HW_PARAM_FIRST_INTERVAL; i <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL; i++)
		p.intervals[i - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL].max = UINT_MAX;
	p.masks[SNDRV_PCM_HW_PARAM_ACCESS].bits[0] = 1U << SNDRV_PCM_ACCESS_RW_INTERLEAVED;
	p.masks[SNDRV_PCM_HW_PARAM_FORMAT].bits[0] = 1U << SNDRV_PCM_FORMAT_S16_LE;
	p.masks[SNDRV_PCM_HW_PARAM_SUBFORMAT].bits[0] = 1U << SNDRV_PCM_SUBFORMAT_STD;
	exact(&p, SNDRV_PCM_HW_PARAM_RATE, RATE);
	exact(&p, SNDRV_PCM_HW_PARAM_CHANNELS, 2);
	exact(&p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, PERIOD);
	exact(&p, SNDRV_PCM_HW_PARAM_PERIODS, 4);
	if (ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &p) < 0) {
		perror("PCM parameters");
		return -1;
	}
	if (ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) < 0) {
		perror("PCM prepare");
		return -1;
	}
	return 0;
}

/* One second of tone, with 20 ms fades and silence between channels. */
static int16_t tone(int frame, int hz)
{
	double gain;

	if (frame < 0 || frame >= RATE)
		return 0;
	gain = fmin(1, fmin(frame, RATE - 1 - frame) / (RATE / 50.0));
	return 500 * gain * sin(2 * M_PI * hz * frame / RATE);
}

static int play(int fd, int audible)
{
	int16_t samples[PERIOD][2] = {};
	int pos, i;

	if (configure(fd))
		return -1;
	for (pos = 0; pos < 4 * RATE; pos += PERIOD) {
		struct snd_xferi x = { .buf = samples, .frames = PERIOD };

		if (audible) {
			for (i = 0; i < PERIOD; i++) {
				samples[i][0] = tone(pos + i - RATE / 2, 440);
				samples[i][1] = tone(pos + i - 2 * RATE, 660);
			}
		}
		if (ioctl(fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &x) < 0) {
			perror("PCM write");
			return -1;
		}
		if (x.result != PERIOD) {
			fprintf(stderr, "Incomplete period at %d (%ld frames)\n", pos, x.result);
			return -1;
		}
	}
	if (ioctl(fd, SNDRV_PCM_IOCTL_DRAIN) < 0) {
		perror("PCM drain");
		return -1;
	}
	printf("Drained %d stereo frames at %d Hz\n", pos, RATE);
	return 0;
}

static int jack_state(int ctl)
{
	struct snd_ctl_elem_value elem = {
		.id = { .iface = SNDRV_CTL_ELEM_IFACE_CARD, .name = "HP Jack" },
	};

	if (ioctl(ctl, SNDRV_CTL_IOCTL_ELEM_READ, &elem) < 0) {
		perror("Headphone jack");
		return -1;
	}
	printf("Headphones %s\n", elem.value.integer.value[0] ? "present" : "absent");
	return !!elem.value.integer.value[0];
}

static int playback(int ctl, int hp, int audible)
{
	const char *amp = hp ? "Headphone Switch" : "Speaker Switch";
	const char *volume = hp ? "Headphone Playback Volume" : "Speaker Playback Volume";
	int pcm, ret = 1;

	if (jack_state(ctl) != hp) {
		fprintf(stderr, "Check the plug before starting the stream\n");
		return 1;
	}
	if (control(ctl, "Speaker Switch", 0) || control(ctl, "Headphone Switch", 0) ||
	    control(ctl, volume, hp ? 55 : 20) || control(ctl, ROUTE, 1) ||
	    control(ctl, amp, 1))
		goto out;
	pcm = open("/dev/snd/pcmC0D0p", O_WRONLY);
	if (pcm < 0) {
		perror("PCM open");
		goto out;
	}
	ret = play(pcm, audible) != 0;
	close(pcm);
out:
	ret |= control(ctl, amp, 0) != 0;
	ret |= control(ctl, ROUTE, 0) != 0;
	return ret;
}

/* Retain only a single period. Print levels, never the microphone samples. */
static int levels(int pcm)
{
	int16_t samples[PERIOD][2];
	int sec, pos, i, ch;

	if (configure(pcm))
		return 1;
	for (sec = 1; sec <= 8; sec++) {
		uint64_t sum[2] = {};
		int peak[2] = {};

		for (pos = 0; pos < RATE; pos += PERIOD) {
			struct snd_xferi x = { .buf = samples, .frames = PERIOD };

			if (ioctl(pcm, SNDRV_PCM_IOCTL_READI_FRAMES, &x) < 0) {
				perror("PCM read");
				return 1;
			}
			if (x.result != PERIOD) {
				fprintf(stderr, "Incomplete capture period (%ld frames)\n",
						x.result);
				return 1;
			}
			for (i = 0; i < PERIOD; i++) {
				for (ch = 0; ch < 2; ch++) {
					int v = abs(samples[i][ch]);

					sum[ch] += v * v;
					if (v > peak[ch])
						peak[ch] = v;
				}
			}
		}
		printf("%ds RMS %.1f %.1f peak %d %d\n", sec,
		       sqrt((double)sum[0] / RATE), sqrt((double)sum[1] / RATE),
		       peak[0], peak[1]);
	}
	return 0;
}

static int capture(int ctl, int live)
{
	int pcm, ret = 1;

	if (control(ctl, "Mic Capture Switch", 0) || control(ctl, "Mic Capture Volume", 23) ||
	    control(ctl, "Mic Array Switch", 1) || control(ctl, MIC_ROUTE, 1) ||
	    control(ctl, "Mic Capture Switch", live))
		goto out;
	pcm = open("/dev/snd/pcmC0D1c", O_RDONLY);
	if (pcm < 0) {
		perror("Capture open");
		goto out;
	}
	ret = levels(pcm);
	close(pcm);
out:
	ret |= control(ctl, "Mic Capture Switch", 0) != 0;
	ret |= control(ctl, MIC_ROUTE, 0) != 0;
	return ret;
}

int main(int argc, char **argv)
{
	int ctl, ret;

	if (argc < 2)
		goto usage;
	ctl = open("/dev/snd/controlC0", O_RDWR);
	if (ctl < 0) {
		perror("Sound card");
		return 1;
	}
	if (argc == 2 && !strcmp(argv[1], "jack"))
		ret = jack_state(ctl) < 0;
	else if (argc == 3 && !strcmp(argv[1], "mic") &&
		 (!strcmp(argv[2], "muted") || !strcmp(argv[2], "levels")))
		ret = capture(ctl, !strcmp(argv[2], "levels"));
	else if (argc == 3 && (!strcmp(argv[1], "speakers") || !strcmp(argv[1], "headphones")) &&
		 (!strcmp(argv[2], "silent") || !strcmp(argv[2], "tones")))
		ret = playback(ctl, !strcmp(argv[1], "headphones"), !strcmp(argv[2], "tones"));
	else {
		close(ctl);
		goto usage;
	}
	close(ctl);
	return ret;
usage:
	fprintf(stderr, "Usage: test-audio jack | mic muted|levels\n"
		"       test-audio speakers|headphones silent|tones\n");
	return 2;
}
