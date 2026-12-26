#include <alsa/asoundlib.h>
#include <errno.h>

int __real_snd_pcm_open(snd_pcm_t **pcm, const char *name,
                        snd_pcm_stream_t stream, int mode);

int __wrap_snd_pcm_open(snd_pcm_t **pcm, const char *name,
                        snd_pcm_stream_t stream, int mode) {
  (void)pcm;
  (void)name;
  (void)stream;
  (void)mode;
  return -ENOENT;
}
