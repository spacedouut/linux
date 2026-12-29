/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __SOUND_SOC_CM7104_H
#define __SOUND_SOC_CM7104_H

struct snd_soc_component;

enum cm7104_output {
	CM7104_OFF,
	CM7104_SPEAKER,
	CM7104_HEADPHONE,
};

int cm7104_get_eq(struct snd_soc_component *component, unsigned int index, u8 *value);
int cm7104_set_eq(struct snd_soc_component *component, unsigned int index, u8 value);
int cm7104_get_speaker_volume(struct snd_soc_component *component, u8 volume[2]);
int cm7104_set_speaker_volume(struct snd_soc_component *component, const u8 volume[2]);
int cm7104_get_headphone_volume(struct snd_soc_component *component, u8 volume[2]);
int cm7104_set_headphone_volume(struct snd_soc_component *component, const u8 volume[2]);
int cm7104_set_aif1_width(struct snd_soc_component *component, bool wide);
void cm7104_power_off(struct snd_soc_component *component);
int cm7104_set_output(struct snd_soc_component *component, enum cm7104_output output);
int cm7104_set_mic_volume(struct snd_soc_component *component, const u8 volume[2],
			  bool active);
int cm7104_set_capture(struct snd_soc_component *component, bool enable,
		       bool array, const u8 volume[2]);

#endif
