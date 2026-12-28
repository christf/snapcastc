#include "alsaplayer.h"
#include "alloc.h"
#include "intercom_client.h"
#include "snapcast.h"
#include "syscallwrappers.h"
#include "util.h"

#include <alsa/asoundlib.h>
#include <math.h>
#include <rubberband/rubberband-c.h>
#include <stdio.h>

#include <soxr.h>

#include "timespec.h"

#define PERIOD_TIME 30000
#define NEAR_MS 1
// The rubberband path never settles within NEAR_MS, so the proportional speed loop updates
// every chunk and amplifies the stretcher's latency/block-quantization jitter into rate wobble
// (audible pulsing). While the displayed write-timing error stays inside this band the last
// applied ratio is held; chunks still pass through the stretcher to keep the stream continuous.
#define RUBBERBAND_HOLD_MS 15.0

// The stretcher is stateful: it is created on first use and kept until uninit, so the time ratio can be
// changed per chunk without resetting the phase. Input and output are interleaved 16-bit, as everywhere
// in the playback pipeline.
void adjust_speed_rubber(pcmChunk *chunk, double factor) {
	alsaplayer_ctx *ctx = &snapctx.alsaplayer_ctx;
	unsigned int inframes = chunk->size / chunk->channels / chunk->frame_size;
	if (!inframes)
		return;

	if (!ctx->rbs) {
		ctx->rbs = rubberband_new(chunk->samples, chunk->channels, RubberBandOptionProcessRealTime, factor, 1);
		if (!ctx->rbs) {
			log_error("could not create the rubberband stretcher, leaving the chunk unadjusted\n");
			return;
		}
	}
	rubberband_set_time_ratio(ctx->rbs, factor);

	unsigned int channels = chunk->channels;
	float *inbuf = snap_alloc(inframes * channels * sizeof(*inbuf));
	float **in = snap_new_array(channels, float *);
	for (unsigned int c = 0; c < channels; c++)
		in[c] = inbuf + (size_t)c * inframes;
	const int16_t *src = (const int16_t *)chunk->data;
	for (unsigned int f = 0; f < inframes; f++)
		for (unsigned int c = 0; c < channels; c++)
			in[c][f] = src[(size_t)f * channels + c] / 32768.0f;

	rubberband_process(ctx->rbs, (const float *const *)in, inframes, 0);
	free(in);

	unsigned int outframes = rubberband_available(ctx->rbs);
	if (!outframes) {
		// pipeline warm-up: the stretcher keeps its output until enough input has arrived
		free(inbuf);
		chunk->size = 0;
		return;
	}

	float *outbuf = snap_alloc(outframes * channels * sizeof(*outbuf));
	float **out = snap_new_array(channels, float *);
	for (unsigned int c = 0; c < channels; c++)
		out[c] = outbuf + (size_t)c * outframes;
	rubberband_retrieve(ctx->rbs, (float *const *)out, outframes);
	free(out);

	int16_t *dst = snap_new_array(outframes * channels, int16_t);
	for (unsigned int f = 0; f < outframes; f++)
		for (unsigned int c = 0; c < channels; c++) {
			float v = outbuf[(size_t)c * outframes + f] * 32768.0f;
			dst[(size_t)f * channels + c] = v > 32767.f ? 32767 : (v < -32768.f ? -32768 : (int16_t)v);
		}
	free(inbuf);
	free(outbuf);

	free(chunk->data);
	chunk->data = (uint8_t *)dst;
	chunk->size = outframes * channels * chunk->frame_size;
}

void adjust_speed_soxr(pcmChunk *chunk, double factor) {
	double orate = chunk->samples * factor;
	size_t olen = (size_t)(chunk->size * orate / chunk->samples + .5);
	size_t odone;

	uint8_t *out = snap_alloc(chunk->size * factor + chunk->size);

	soxr_quality_spec_t quality_spec = soxr_quality_spec(SOXR_QQ, 0);   // TODO: make this configurable - Raspi: SOXR_QQ, desktop: SOXR_LQ
	soxr_io_spec_t io_spec = soxr_io_spec(SOXR_INT16_I, SOXR_INT16_I);  // TODO this should not be hard-coded.

	soxr_error_t error = soxr_oneshot(chunk->samples, orate, chunk->channels, chunk->data, chunk->size / chunk->channels / chunk->frame_size,
					  NULL, out, olen, &odone, &io_spec, &quality_spec, NULL);

	log_debug("len: %d, olen: %d odone: %d sox-error: %d\n", chunk->size, olen, odone, error);
	free(chunk->data);
	chunk->data = out;
	chunk->size = olen;
}

void adjust_speed_simple(pcmChunk *chunk, double factor) {
	// stretch by removing or inserting a single frame at the end of the chunk.
	// Beware: This reduces ability to sync when larger chunks are used and the logic does not consider the factor at all beyond it being larger
	// or smaller than 1.
	if (factor == 1)
		return;
	else if (factor < 1) {
		chunk->size = chunk->size - chunk->channels * chunk->frame_size;
	} else {
		uint8_t *out = snap_alloc(chunk->size + chunk->channels * chunk->frame_size);
		memcpy(out, chunk->data, chunk->size);
		size_t framebytes = (size_t)chunk->channels * chunk->frame_size;
		memcpy(&out[chunk->size], &chunk->data[chunk->size - framebytes], framebytes);
		free(chunk->data);
		chunk->data = out;
		chunk->size = chunk->size + chunk->channels * chunk->frame_size;
	}
}

void adjust_speed(pcmChunk *chunk, const struct timespec starting_playback, const timediff *displayed) {
	double factor = 1;
	if (snapctx.alsaplayer_ctx.use_rubberband) {
		// Control from the caller's displayed tdiff (write-ready vs next chunk's play_at): the
		// internal tdiff re-fetches nextchunk_playat and adds the chunk duration, so it carries
		// the stretcher's latency/block-quantization jitter, which the proportional loop
		// amplifies into rate wobble (audible pulsing). Inside the hold band keep the last ratio
		// so steady-state jitter cannot modulate playback rate; outside it, correct gently from
		// the displayed error. NOTE: true milliseconds here (the soxr formula works in deciseconds).
		double shown_ms = displayed->sign * (displayed->time.tv_sec * 1000.0 + (double)displayed->time.tv_nsec / 1000000.0);
		if (fabs(shown_ms) < RUBBERBAND_HOLD_MS && snapctx.alsaplayer_ctx.last_rubber_factor > 0)
			factor = snapctx.alsaplayer_ctx.last_rubber_factor;
		else {
			factor = 1 - shown_ms / (chunk_getduration_ms(chunk) * 10.0);
			snapctx.alsaplayer_ctx.last_rubber_factor = factor;
		}
	} else {
		struct timespec nextchunk_playat = intercom_get_time_next_audiochunk(&snapctx.intercom_ctx);
		struct timespec chunk_play_end = timeAddMs(&starting_playback, chunk_getduration_ms(chunk));
		timediff tdiff = timeSub(&chunk_play_end, &nextchunk_playat);
		factor = (1 - (tdiff.sign * ((tdiff.time.tv_sec * 100.0 + (double)tdiff.time.tv_nsec / 100000L) / chunk_getduration_ms(chunk) / 10)));
	}
	if (factor > 2)
		factor = 2;
	if (factor < 0.5)
		factor = 0.5;
	log_debug("adjusting speed using factor %e\n", factor);

	// adjust_speed_simple(chunk, factor);
	if (snapctx.alsaplayer_ctx.use_rubberband)
		adjust_speed_rubber(chunk, factor);
	else
		adjust_speed_soxr(chunk, factor);
}

void decode_first_input(void *d) {
	(void)d;
	pcmChunk *p;
	intercom_peeknextaudiochunk(&snapctx.intercom_ctx, &p);
	if (chunk_decode(p))
		log_debug("decoded outside of time critical processing, in decode_first_input\n");
}

int timing_off_silence_chunk(pcmChunk *p, const timediff *tdiff) {
	log_error("Timing is not even close, ");
	if (tdiff->sign < 0) {
		log_error("we are ahead by %s seconds, replacing data with silence, stopping playback and re-adjusting timing.\n",
			  print_timespec(&tdiff->time));
		memset(p->data, 0, p->size);
		p->play_at_tv_sec = 0;

		snapctx.alsaplayer_ctx.playing = false;
		snapctx.alsaplayer_ctx.empty_chunks_in_row = 0;
		chunk_decode(p);  // seeing how we have plenty of time now, we might as well spend it and decode the next chunk already
	}
	return -1;
}

int getchunk(pcmChunk *p, size_t delay_frames) {
	struct timespec ctime, nextchunk_playat;
	obtainsystime(&ctime);
	size_t delay_ms_alsa = delay_frames * 1000 / snapctx.alsaplayer_ctx.rate;
	const struct timespec ts_alsa_ready = timeAddMs(&ctime, delay_ms_alsa + snapctx.alsaplayer_ctx.latency_ms);
	timediff tdiff = {};
	bool is_near, is_close, attempting_start_and_overshot, chunk_is_in_past;

	do {
		nextchunk_playat = intercom_get_time_next_audiochunk(&snapctx.intercom_ctx);
		tdiff = timeSub(&ts_alsa_ready, &nextchunk_playat);

		is_near = timespec_isnear(&ts_alsa_ready, &nextchunk_playat, NEAR_MS);
		is_close = timespec_isnear(&ts_alsa_ready, &nextchunk_playat, NOT_EVEN_CLOSE_MS);
		attempting_start_and_overshot = ((!snapctx.alsaplayer_ctx.playing) && (timespec_cmp(ts_alsa_ready, nextchunk_playat) >= 0));

		chunk_is_in_past = (tdiff.sign > 0 && !is_near && !attempting_start_and_overshot);

		if (chunk_is_in_past && !is_close && !chunk_is_empty(p)) {
			log_error("we are behind by %s seconds: dropping chunk that was meant to be played at %s\n", print_timespec(&tdiff.time),
				  print_timespec(&nextchunk_playat));
			if (intercom_getnextaudiochunk(&snapctx.intercom_ctx, p))
				chunk_free_members(p);
		}
	} while (chunk_is_in_past && !is_close && !chunk_is_empty(p));

	if (snapctx.alsaplayer_ctx.playing || (attempting_start_and_overshot) || is_near) {
		if (!intercom_getnextaudiochunk(&snapctx.intercom_ctx, p)) {
			get_emptychunk(p, 50);
			snapctx.alsaplayer_ctx.empty_chunks_in_row++;
			if (snapctx.alsaplayer_ctx.empty_chunks_in_row > 5)
				snapctx.alsaplayer_ctx.playing = false;
		} else {
			snapctx.alsaplayer_ctx.playing = true;
			snapctx.alsaplayer_ctx.empty_chunks_in_row = 0;
			post_task(&snapctx.taskqueue_ctx, 0, 0, decode_first_input, NULL, NULL);
			reschedule_task(&snapctx.taskqueue_ctx, snapctx.alsaplayer_ctx.close_task, (1.2 * snapctx.bufferms) / 1000,
					(int)(1.2 * snapctx.bufferms) % 1000);
			chunk_decode(p);
			// rubberband must see every chunk: bypassing near chunks would splice the raw
			// input timeline onto the stretcher's latency-offset one, and the phase jump clicks
			if (!is_near || snapctx.alsaplayer_ctx.use_rubberband)
				adjust_speed(p, ts_alsa_ready, &tdiff);
		}
	} else {
		int sleep_ms = NOT_EVEN_CLOSE_MS;
		if (tdiff.sign > 0)
			sleep_ms = 0;
		else if (tdiff.time.tv_sec == 0)
			sleep_ms = tdiff.time.tv_nsec / 1000000L;
		get_emptychunk(p, sleep_ms);
	}

	log_verbose("status: %d chunk: chunksize: %d current time: %s, play_at: %s difference: %s sign: %d empty %d\n",
		    snapctx.alsaplayer_ctx.playing, p->size, print_timespec(&ctime), print_timespec(&ts_alsa_ready), print_timespec(&tdiff.time),
		    tdiff.sign, chunk_is_empty(p));

	return p->size;
}

void alsaplayer_handle(alsaplayer_ctx *ctx) {
	snd_pcm_sframes_t pcm;
	snd_pcm_sframes_t delayp = 0;
	pcmChunk chunk = {};
	// initialize chunk. This will only be used if empty chunks are generated because of timing issues
	chunk.samples = ctx->rate;
	chunk.channels = ctx->channels;
	chunk.frame_size = ctx->frame_size;

	if (snd_pcm_delay(ctx->pcm_handle, &delayp) < 0) {
		log_verbose("could not obtain pcm delay\n");
		delayp = 0;  // set default
	}

	int ret;

	if (!ctx->overflow)
		ret = getchunk(&chunk, delayp);
	else {
		chunk = *ctx->overflow;
		ret = chunk.size;
		log_debug("writing %d overflow bytes (%d frames) to PCM %d\n", chunk.size, chunk.size / chunk.channels / chunk.frame_size);
	}

	if (ret == 0) {
		log_error("end of data\n");
	} else if (ret == -1) {	 // dropping chunk
		return;
	}

	if (!(chunk.channels && chunk.frame_size && chunk.size)) {
		log_error("retrieved zero chunk, not writing to alsa device\n");
		return;
	}

	if ((pcm = snd_pcm_writei(ctx->pcm_handle, chunk.data, chunk.size / chunk.channels / chunk.frame_size)) == -EPIPE) {
		log_error("Alsa buffer drained. This will be audible.\n");
		snd_pcm_prepare(ctx->pcm_handle);
		pcm = snd_pcm_writei(ctx->pcm_handle, chunk.data, chunk.size / chunk.channels / chunk.frame_size);
	}

	if (pcm < 0) {
		log_error("ERROR. Can't write to PCM device. %s, snd_pcm_recover(%d)\n", snd_strerror(pcm),
			  (int)snd_pcm_recover(ctx->pcm_handle, pcm, 0));
		pcm = snd_pcm_writei(ctx->pcm_handle, chunk.data, chunk.size / chunk.channels / chunk.frame_size);
	}

	if (pcm < chunk.size / chunk.channels / chunk.frame_size) {
		log_debug("delay frames (split): %d\n", delayp);
		if (!ctx->overflow) {
			ctx->overflow = snap_alloc(sizeof(pcmChunk));
			chunk_copy_meta(ctx->overflow, &chunk);
			ctx->overflow->data = chunk.data;
		}
		pcmchunk_shaveoff(ctx->overflow, pcm);

		log_debug("Wrote %d/%d frames to pcm - splitting chunk to write the rest later\n", pcm,
			  chunk.size / chunk.channels / chunk.frame_size);
	} else if (pcm == chunk.size / chunk.channels / chunk.frame_size) {
		log_debug("delay frames: %d\n", delayp);
		if (chunk.size) {
			chunk_free_members(&chunk);
		}
		free(ctx->overflow);
		ctx->overflow = NULL;
	}
}

void alsaplayer_uninit_task(void *d) {
	alsaplayer_ctx *ctx = (alsaplayer_ctx *)d;
	log_verbose("uninitializing alsa after timeout\n");
	alsaplayer_uninit(ctx);
}

void alsaplayer_pcm_list(void) {
	void **hints, **n;
	char *name, *descr, *io;
	pcm pcmDevice;

	if (snd_device_name_hint(-1, "pcm", &hints) < 0)
		return;
	n = hints;
	size_t idx = 0;
	while (*n != NULL) {
		name = snd_device_name_get_hint(*n, "NAME");
		descr = snd_device_name_get_hint(*n, "DESC");
		io = snd_device_name_get_hint(*n, "IOID");
		if (io != NULL && strcmp(io, "Output") != 0)
			goto __end;
		pcmDevice.name = name;

		if (descr == NULL) {
			pcmDevice.description = "";
		} else {
			pcmDevice.description = descr;
		}
		pcmDevice.id = idx++;
		log_error("PCM DEVICE name: %s id: %d description: %s\n", pcmDevice.name, pcmDevice.id, pcmDevice.description);

	__end:
		if (name != NULL)
			free(name);
		if (descr != NULL)
			free(descr);
		if (io != NULL)
			free(io);
		++n;
	}
	snd_device_name_free_hint(hints);
}

void alsaplayer_remove_task(alsaplayer_ctx *ctx) {
	if (ctx->close_task) {
		drop_task(&snapctx.taskqueue_ctx, ctx->close_task);
	}
	ctx->close_task = NULL;
}

void alsaplayer_uninit(alsaplayer_ctx *ctx) {
	if (ctx->rbs) {
		rubberband_delete(ctx->rbs);
		ctx->rbs = NULL;
	}
	ctx->last_rubber_factor = 0;
	if (!ctx->initialized) {
		snd_config_update_free_global();
		return;
	}

	if (ctx->pcm_handle) {
		snd_pcm_nonblock(ctx->pcm_handle, 0);
		snd_pcm_drain(ctx->pcm_handle);
		snd_pcm_hw_free(ctx->pcm_handle);
		snd_pcm_close(ctx->pcm_handle);
	}
	snd_config_update_free_global();
	ctx->initialized = ctx->playing = false;
	free(ctx->ufds);
	ctx->ufds = NULL;
	if (ctx->params)
		snd_pcm_hw_params_free(ctx->params);
	ctx->params = NULL;
	ctx->pcm_handle = NULL;

	if (ctx->main_poll_fd)
		for (int i = 0; i < ctx->pollfd_count && i < ctx->main_poll_fd_capacity; ++i) {
			log_verbose("uninitializing alsa fd %d on index %d\n", ctx->main_poll_fd[i].fd, i);
			ctx->main_poll_fd[i].fd = -(ctx->main_poll_fd[i]).fd;
		}
	if (ctx->close_task) {
		drop_task(&snapctx.taskqueue_ctx, ctx->close_task);
		ctx->close_task = NULL;
	}
}

static void alsaplayer_init_cleanup(alsaplayer_ctx *ctx) {
	if (ctx->params) {
		snd_pcm_hw_params_free(ctx->params);
		ctx->params = NULL;
	}
	if (ctx->pcm_handle) {
		snd_pcm_close(ctx->pcm_handle);
		ctx->pcm_handle = NULL;
	}
	snd_config_update_free_global();
}

void init_alsafd(alsaplayer_ctx *ctx) {
	if (!ctx->initialized || !ctx->pcm_handle)
		return;
	if (!ctx->main_poll_fd || ctx->pollfd_count > ctx->main_poll_fd_capacity) {
		log_error("ALSA requires %d poll descriptors but only %d slots are available\n", ctx->pollfd_count, ctx->main_poll_fd_capacity);
		alsaplayer_uninit(ctx);
		return;
	}
	int err = 0;
	if ((err = snd_pcm_poll_descriptors(ctx->pcm_handle, ctx->main_poll_fd, ctx->pollfd_count)) < 0) {
		log_error("Unable to obtain ALSA poll descriptors for audio playback: %s\n", snd_strerror(err));
		alsaplayer_uninit(ctx);
	}
}

void mixer_init(alsaplayer_ctx *ctx) {
	snd_mixer_open(&ctx->mixer_handle, 0);	// mode is unused => setting 0
	snd_mixer_attach(ctx->mixer_handle, ctx->card);
	snd_mixer_selem_register(ctx->mixer_handle, NULL, NULL);
	snd_mixer_load(ctx->mixer_handle);

	snd_mixer_selem_id_malloc(&ctx->sid);
	snd_mixer_selem_id_set_index(ctx->sid, 0);
	snd_mixer_selem_id_set_name(ctx->sid, ctx->mixer);
	ctx->mixer_elem = snd_mixer_find_selem(ctx->mixer_handle, ctx->sid);

	if (ctx->mixer_elem)
		snd_mixer_selem_get_playback_volume_range(ctx->mixer_elem, &ctx->mixer_min, &ctx->mixer_max);
	else {
		ctx->is_softvol = true;
		ctx->softvol_level = 100;
		log_error("could not initialize mixer %s. Continuing with bogus volume values. You will not be able to control the volume\n.",
			  ctx->mixer);
	}
}

void mixer_uninit(alsaplayer_ctx *ctx) {
	snd_mixer_selem_id_free(ctx->sid);
	snd_mixer_free(ctx->mixer_handle);
	snd_mixer_detach(ctx->mixer_handle, ctx->card);
	snd_mixer_close(ctx->mixer_handle);
	ctx->sid = NULL;
	ctx->mixer_elem = NULL;
	ctx->mixer_handle = NULL;
}

uint8_t obtain_volume(alsaplayer_ctx *ctx) {
	long volume = 0;
	uint8_t ret = ctx->softvol_level;
	if (!ctx->is_softvol) {
		mixer_init(ctx);
		if (ctx->mixer_elem) {
			snd_mixer_selem_get_playback_volume(ctx->mixer_elem, SND_MIXER_SCHN_MONO, &volume);
			ret = (uint8_t)(round((double)volume * 100 / ctx->mixer_max));
			log_debug("Obtained volume (raw): %d\n", ret);
		}
		mixer_uninit(ctx);
	}
	return ret;
}

void adjustVolume(alsaplayer_ctx *ctx, uint8_t volume) {
	if (ctx->is_softvol) {
		ctx->softvol_level = volume;
	} else {
		mixer_init(ctx);
		if (ctx->mixer_elem)
			snd_mixer_selem_set_playback_volume_all(ctx->mixer_elem, volume * ctx->mixer_max / 100);
		mixer_uninit(ctx);
	}
}

void alsaplayer_init(alsaplayer_ctx *ctx) {
	unsigned int tmp;
	snd_pcm_uframes_t buffer_size;
	int err;

	ctx->empty_chunks_in_row = 0;
	ctx->playing = false;
	ctx->overflow = NULL;
	ctx->mixer_handle = NULL;

	if (ctx->initialized)
		return;

	log_verbose("initializing alsa\n");

	int buff_size;

	ctx->pcm_handle = NULL;
	if ((err = snd_pcm_open(&ctx->pcm_handle, ctx->pcm.name, SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK)) < 0) {
		log_error("ERROR: Cannot open \"%s\" PCM device. %s\n", ctx->pcm.name, snd_strerror(err));
		return;
	}

	snd_pcm_hw_params_malloc(&ctx->params);
	snd_pcm_hw_params_any(ctx->pcm_handle, ctx->params);

	if ((err = snd_pcm_hw_params_set_access(ctx->pcm_handle, ctx->params, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0) {
		log_error("ERROR: Can't set interleaved mode. %s\n", snd_strerror(err));
		alsaplayer_init_cleanup(ctx);
		return;
	}

	snd_pcm_format_t snd_pcm_format;
	if (ctx->frame_size == 1)
		snd_pcm_format = SND_PCM_FORMAT_S8;
	else if (ctx->frame_size == 2)
		snd_pcm_format = SND_PCM_FORMAT_S16_LE;
	else if (ctx->frame_size == 3)
		snd_pcm_format = SND_PCM_FORMAT_S24_LE;
	else if (ctx->frame_size == 4)
		snd_pcm_format = SND_PCM_FORMAT_S32_LE;
	else {
		log_error("unsupported format: frame_size %lu\n", ctx->frame_size);
		alsaplayer_init_cleanup(ctx);
		return;
	}

	if ((err = snd_pcm_hw_params_set_format(ctx->pcm_handle, ctx->params, snd_pcm_format)) < 0) {
		log_error("ERROR: Can't set format. %s\n", snd_strerror(err));
		alsaplayer_init_cleanup(ctx);
		return;
	}

	if ((err = snd_pcm_hw_params_set_channels(ctx->pcm_handle, ctx->params, ctx->channels)) < 0) {
		log_error("ERROR: Can't set channels number. %s\n", snd_strerror(err));
		alsaplayer_init_cleanup(ctx);
		return;
	}

	if ((err = snd_pcm_hw_params_set_rate_near(ctx->pcm_handle, ctx->params, &ctx->rate, 0)) < 0) {
		log_error("ERROR: Can't set rate. %s\n", snd_strerror(err));
		alsaplayer_init_cleanup(ctx);
		return;
	}

	snd_pcm_hw_params_get_period_time_max(ctx->params, &tmp, 0);
	if (tmp > PERIOD_TIME)
		tmp = PERIOD_TIME;

	unsigned int buffer_time = 20 * tmp;
	snd_pcm_hw_params_set_period_time_near(ctx->pcm_handle, ctx->params, &tmp, 0);
	snd_pcm_hw_params_set_buffer_time_near(ctx->pcm_handle, ctx->params, &buffer_time, 0);

	if ((err = snd_pcm_hw_params(ctx->pcm_handle, ctx->params)) < 0) {
		log_error("ERROR: Can't set hardware parameters. %s\n", snd_strerror(err));
		alsaplayer_init_cleanup(ctx);
		return;
	}

	log_verbose("PCM name: '%s'\n", snd_pcm_name(ctx->pcm_handle));
	log_verbose("PCM state: %s\n", snd_pcm_state_name(snd_pcm_state(ctx->pcm_handle)));

	snd_pcm_hw_params_get_channels(ctx->params, &tmp);
	log_verbose("channels: %i ", tmp);

	snd_pcm_hw_params_get_rate(ctx->params, &tmp, 0);
	log_verbose("rate: %d bps\n", tmp);

	snd_pcm_hw_params_get_period_size(ctx->params, &ctx->frames, 0);
	log_verbose("frames: %ld\n", ctx->frames);

	buff_size = ctx->frames * ctx->channels * ctx->frame_size /* 2 -> sample size */;
	log_verbose("alsa requested buff_size: %d\n", buff_size);

	snd_pcm_hw_params_get_period_time(ctx->params, &tmp, NULL);
	log_verbose("period time: %d\n", tmp);

	snd_pcm_hw_params_get_buffer_size(ctx->params, &buffer_size);

	ctx->pollfd_count = snd_pcm_poll_descriptors_count(ctx->pcm_handle);
	assert(ctx->pollfd_count > 0);

	log_verbose("pollfd_count: %d\n", ctx->pollfd_count);
	ctx->ufds = snap_alloc(ctx->pollfd_count * sizeof(struct pollfd));

	if ((err = snd_pcm_poll_descriptors(ctx->pcm_handle, ctx->ufds, ctx->pollfd_count)) < 0)
		exit_error("Unable to obtain poll descriptors for playback: %s\n", snd_strerror(err));

	snd_pcm_sw_params_alloca(&ctx->swparams);

	snd_pcm_sw_params_current(ctx->pcm_handle, ctx->swparams);

	snd_pcm_sw_params_set_avail_min(ctx->pcm_handle, ctx->swparams, ctx->frames);

	snd_pcm_sw_params_set_start_threshold(ctx->pcm_handle, ctx->swparams, buffer_size / 2);
	log_verbose("start threshold is: %d\n", buffer_size / 2);

	snd_pcm_sw_params(ctx->pcm_handle, ctx->swparams);

	ctx->close_task = post_task(&snapctx.taskqueue_ctx, (snapctx.bufferms * 1.2) / 1000, (int)(snapctx.bufferms * 1.2) % 1000,
				    alsaplayer_uninit_task, NULL, ctx);
	ctx->initialized = true;
}

bool is_alsafd(const int fd, const alsaplayer_ctx *ctx) {
	for (int i = 0; ctx->initialized && i < ctx->pollfd_count; i++) {
		struct pollfd *pfd = &ctx->ufds[i];

		if (fd == pfd->fd)
			return true;
	}

	return false;
}
