/* xzile-speech: speech to text for speech-input, with whisper.cpp

   Copyright (c) 2026 Zeyi2 <zeyi2@nekoarch.cc>

   This file is part of XZile.

   XZile is free software; you can redistribute it and/or modify it
   under the terms of the GNU General Public License as published by
   the Free Software Foundation; either version 3, or (at your option)
   any later version.

   XZile is distributed in the hope that it will be useful, but
   WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
   General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, see <https://www.gnu.org/licenses/>.  */

/* The editor runs this helper for speech-input (speech.c), so that the
   editor itself keeps needing only the C library. It is linked
   statically with whisper.cpp (built by `make speech'), which runs on
   the GPU with Metal on macOS. The microphone is read with AudioQueue
   on macOS and with SDL on Linux.

     xzile-speech record MODEL       Record until SIGUSR1, then transcribe.
     xzile-speech start              Start the shared microphone service.
     xzile-speech serve MODEL        Run the service in the foreground.
     xzile-speech transcribe MODEL WAV
     xzile-speech download MODEL     Fetch the model, verified, to MODEL.

   With XZILE_SPEECH_FILE set to a WAV file, `record' plays that file
   in real time instead of reading the microphone, and stops at its end.

   The editor reads the standard output and error as one stream, so
   what it is told is on lines that start with "@xzs "; anything else,
   such as what curl prints, is only shown if the helper fails:

     @xzs state recording|loading|transcribing|downloading|verifying
     @xzs ready                The model is loaded.
     @xzs level L MS           The level, 0 to 100, of the last 50 ms of
                               sound, and the milliseconds recorded.
     @xzs silent               The microphone gives nothing but zeros.
     @xzs limit                The recording reached MAX_SECONDS.
     @xzs progress P           Percent done, at least every 100 ms
                               while transcribing or downloading.
     @xzs bytes DONE TOTAL     Of the download.
     @xzs text TEXT            What was said, on one line, in UTF-8.
     @xzs empty                Nothing was said.
     @xzs done                 The download is complete.
     @xzs error MESSAGE

   A level line comes every 50 ms, a progress line every 100 ms, and
   the text is cut to MAX_TEXT bytes, so the editor's buffering stays
   bounded. SIGHUP or SIGTERM stops everything at once; a download
   removes its partial file. */

#if !defined(__APPLE__) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>

#include "speech_client.h"
#include "whisper.h"

#ifdef __APPLE__
#include <AudioToolbox/AudioToolbox.h>
#else
#include <SDL.h>
#endif

#ifndef VERSION
#define VERSION "unknown"
#endif
#ifndef WHISPER_CPP_VERSION
#define WHISPER_CPP_VERSION "unknown"
#endif

/* The one model: whisper large-v3-turbo, multilingual, from the
   whisper.cpp repository on Hugging Face, pinned to a commit. */
#define MODEL_NAME "ggml-large-v3-turbo.bin"
#define MODEL_URL "https://huggingface.co/ggerganov/whisper.cpp/resolve/" \
	"5359861c739e955e79d9a303bcbc70fb988958b1/" MODEL_NAME
#define MODEL_SIZE 1624555275LL
#define MODEL_SHA256 "1fc70f774d38eb169993ac391eea357ef47c88757ef72ee5943879b7e8e2bc69"

#define RATE 16000
#define MAX_SECONDS 300
#define MAX_SAMPLES ((size_t) RATE * MAX_SECONDS)
#define LEVEL_MS 50
#define TICK_MS 100
#define MAX_TEXT 32768

static volatile sig_atomic_t stop_requested, quit_requested;

static void
on_stop (int sig)
{
	(void) sig;
	stop_requested = 1;
}

static void
on_quit (int sig)
{
	(void) sig;
	quit_requested = 1;
}

static int64_t
now_ms (void)
{
	struct timespec ts;
	clock_gettime (CLOCK_MONOTONIC, &ts);
	return (int64_t) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void
sleep_ms (int ms)
{
	struct timespec ts = { ms / 1000, (long) (ms % 1000) * 1000000L };
	nanosleep (&ts, NULL);
}

/* The main thread reports at least every 100 ms during a session.
   Check for control input and competing clients at the same time. */
static int listener = -1;
static FILE *client;

static bool
check_client (void)
{
	struct pollfd fds[] = { { listener, POLLIN, 0 }, { fileno (client), POLLIN, 0 } };
	if (poll (fds, 2, 0) < 0)
		return errno == EINTR;
	if (fds[0].revents & POLLIN) {
		int fd = accept (listener, NULL, NULL);
		if (fd >= 0) {
			static const char busy[] = "@xzs error Speech service busy\n\1";
			write (fd, busy, sizeof busy - 1);
			close (fd);
		}
	}
	if (fds[1].revents) {
		char cmd;
		if (read (fds[1].fd, &cmd, 1) != 1 || cmd != 'S')
			return false;
		stop_requested = 1;
	}
	return true;
}

/* A line for the editor. Returns false if it can no longer be told. */
static bool
say (const char *fmt, ...)
{
	if (client != NULL && !check_client ())
		return false;
	FILE *out = client != NULL ? client : stdout;
	va_list ap;
	va_start (ap, fmt);
	fputs ("@xzs ", out);
	vfprintf (out, fmt, ap);
	fputc ('\n', out);
	va_end (ap);
	return fflush (out) == 0 && !ferror (out);
}

static int
fail (const char *fmt, ...)
{
	char msg[1024];
	va_list ap;
	va_start (ap, fmt);
	vsnprintf (msg, sizeof msg, fmt, ap);
	va_end (ap);
	for (char *p = msg; *p != '\0'; p++)
		if ((unsigned char) *p < ' ')
			*p = ' ';
	say ("error %s", msg);
	return 1;
}

static int
ncpus (void)
{
	long n = sysconf (_SC_NPROCESSORS_ONLN);
	return n < 1 ? 1 : n > 8 ? 8 : (int) n;
}


/* Audio recorded, at RATE samples a second, mono. The capture thread
   appends; the main thread reads what is there. */

static float *samples;
static size_t nsamples;
static pthread_mutex_t samples_lock = PTHREAD_MUTEX_INITIALIZER;

static void
append_samples_locked (const float *s, size_t n)
{
	if (n > MAX_SAMPLES - nsamples)
		n = MAX_SAMPLES - nsamples;
	memcpy (samples + nsamples, s, n * sizeof (float));
	nsamples += n;
}

static void
append_samples (const float *s, size_t n)
{
	pthread_mutex_lock (&samples_lock);
	append_samples_locked (s, n);
	pthread_mutex_unlock (&samples_lock);
}

static size_t
samples_recorded (void)
{
	pthread_mutex_lock (&samples_lock);
	size_t n = nsamples;
	pthread_mutex_unlock (&samples_lock);
	return n;
}


/* WAV files, for XZILE_SPEECH_FILE and `transcribe': PCM of 8, 16, 24
   or 32 bits, or 32-bit float, any rate and channels, made mono at
   RATE. */

static uint32_t
le32 (const unsigned char *p)
{
	return (uint32_t) p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24;
}

static unsigned
le16 (const unsigned char *p)
{
	return (unsigned) p[0] | (unsigned) p[1] << 8;
}

static float *
read_wav (const char *path, size_t *count, char *err, size_t errlen)
{
	FILE *f = fopen (path, "rb");
	if (f == NULL) {
		snprintf (err, errlen, "Cannot open %s: %s", path, strerror (errno));
		return NULL;
	}
	unsigned char hdr[12], ch[8], fmt[40];
	unsigned format = 0, channels = 0, bits = 0;
	uint32_t rate = 0;
	unsigned char *data = NULL;
	uint32_t data_len = 0;
	if (fread (hdr, 1, 12, f) != 12 || memcmp (hdr, "RIFF", 4) != 0 || memcmp (hdr + 8, "WAVE", 4) != 0) {
		snprintf (err, errlen, "%s is not a WAV file", path);
		fclose (f);
		return NULL;
	}
	while (fread (ch, 1, 8, f) == 8) {
		uint32_t len = le32 (ch + 4);
		if (memcmp (ch, "fmt ", 4) == 0 && len >= 16) {
			size_t n = len < sizeof fmt ? len : sizeof fmt;
			if (fread (fmt, 1, n, f) != n)
				break;
			format = le16 (fmt);
			channels = le16 (fmt + 2);
			rate = le32 (fmt + 4);
			bits = le16 (fmt + 14);
			if (format == 0xfffe && n >= 26)
				format = le16 (fmt + 24);	/* The subformat. */
			if (len > n)
				fseek (f, (long) (len - n), SEEK_CUR);
		} else if (memcmp (ch, "data", 4) == 0) {
			data = malloc (len > 0 ? len : 1);
			if (data == NULL) {
				snprintf (err, errlen, "Out of memory reading %s", path);
				fclose (f);
				return NULL;
			}
			data_len = (uint32_t) fread (data, 1, len, f);
			break;
		} else if (fseek (f, (long) (len + (len & 1)), SEEK_CUR) != 0)
			break;
	}
	fclose (f);
	bool ok = (format == 1 && (bits == 8 || bits == 16 || bits == 24 || bits == 32)) ||
		(format == 3 && bits == 32);
	if (data == NULL || !ok || channels == 0 || rate == 0) {
		snprintf (err, errlen, "%s: unsupported WAV format (want PCM or 32-bit float)", path);
		free (data);
		return NULL;
	}

	size_t bps = bits / 8, frames = data_len / (bps * channels);
	float *mono = malloc ((frames > 0 ? frames : 1) * sizeof (float));
	if (mono == NULL) {
		snprintf (err, errlen, "Out of memory reading %s", path);
		free (data);
		return NULL;
	}
	for (size_t i = 0; i < frames; i++) {
		double sum = 0;
		for (unsigned c = 0; c < channels; c++) {
			const unsigned char *p = data + (i * channels + c) * bps;
			double v;
			if (format == 3) {
				float fv;
				memcpy (&fv, p, 4);
				v = fv;
			} else if (bits == 8)
				v = (p[0] - 128) / 128.0;
			else if (bits == 16)
				v = (int16_t) le16 (p) / 32768.0;
			else if (bits == 24)
				v = (int32_t) ((uint32_t) p[0] << 8 | (uint32_t) p[1] << 16 | (uint32_t) p[2] << 24) / 2147483648.0;
			else
				v = (int32_t) le32 (p) / 2147483648.0;
			sum += v;
		}
		mono[i] = (float) (sum / channels);
	}
	free (data);

	if (rate == RATE) {
		*count = frames;
		return mono;
	}
	/* Linear interpolation is enough for speech recognition. */
	size_t n = (size_t) ((double) frames * RATE / rate);
	float *out = malloc ((n > 0 ? n : 1) * sizeof (float));
	if (out == NULL) {
		snprintf (err, errlen, "Out of memory reading %s", path);
		free (mono);
		return NULL;
	}
	for (size_t i = 0; i < n; i++) {
		double pos = (double) i * rate / RATE;
		size_t k = (size_t) pos;
		double t = pos - (double) k;
		float a = mono[k < frames ? k : frames - 1], b = mono[k + 1 < frames ? k + 1 : frames - 1];
		out[i] = (float) (a + (b - a) * t);
	}
	free (mono);
	*count = n;
	return out;
}


/* Capture from the microphone. */

#ifdef __APPLE__

#define AQ_BUFFERS 3
static AudioQueueRef queue;
static bool queue_running;	/* Under samples_lock. */

static void
aq_input (void *data, AudioQueueRef q, AudioQueueBufferRef buf, const AudioTimeStamp *start,
	  UInt32 npackets, const AudioStreamPacketDescription *desc)
{
	(void) data;
	(void) start;
	(void) npackets;
	(void) desc;
	pthread_mutex_lock (&samples_lock);
	append_samples_locked ((const float *) buf->mAudioData, buf->mAudioDataByteSize / sizeof (float));
	bool running = queue_running;
	pthread_mutex_unlock (&samples_lock);
	if (running)
		AudioQueueEnqueueBuffer (q, buf, 0, NULL);
}

static void
set_queue_running (bool running)
{
	pthread_mutex_lock (&samples_lock);
	queue_running = running;
	pthread_mutex_unlock (&samples_lock);
}

static bool
capture_start (char *err, size_t errlen)
{
	AudioStreamBasicDescription fmt;
	memset (&fmt, 0, sizeof fmt);
	fmt.mSampleRate = RATE;
	fmt.mFormatID = kAudioFormatLinearPCM;
	fmt.mFormatFlags = kLinearPCMFormatFlagIsFloat | kLinearPCMFormatFlagIsPacked;
	fmt.mBitsPerChannel = 32;
	fmt.mChannelsPerFrame = 1;
	fmt.mFramesPerPacket = 1;
	fmt.mBytesPerFrame = 4;
	fmt.mBytesPerPacket = 4;
	/* No run loop: the callback runs on a thread of the queue's own. */
	OSStatus st = AudioQueueNewInput (&fmt, aq_input, NULL, NULL, NULL, 0, &queue);
	if (st != noErr) {
		snprintf (err, errlen, "No microphone (AudioQueue error %d)", (int) st);
		return false;
	}
	for (int i = 0; i < AQ_BUFFERS; i++) {
		AudioQueueBufferRef buf;
		if (AudioQueueAllocateBuffer (queue, RATE / 20 * sizeof (float), &buf) == noErr)
			AudioQueueEnqueueBuffer (queue, buf, 0, NULL);
	}
	set_queue_running (true);
	st = AudioQueueStart (queue, NULL);
	if (st != noErr) {
		set_queue_running (false);
		AudioQueueDispose (queue, true);
		snprintf (err, errlen, "Cannot start the microphone (AudioQueue error %d); allow access to it "
			  "in System Settings, Privacy & Security, Microphone", (int) st);
		return false;
	}
	return true;
}

static void
capture_stop (void)
{
	set_queue_running (false);
	AudioQueueStop (queue, true);
	AudioQueueDispose (queue, true);
}

#else

static SDL_AudioDeviceID device;

static void
sdl_input (void *data, Uint8 *stream, int len)
{
	(void) data;
	append_samples ((const float *) stream, (size_t) len / sizeof (float));
}

static bool
capture_start (char *err, size_t errlen)
{
	if (SDL_Init (SDL_INIT_AUDIO) != 0) {
		snprintf (err, errlen, "No sound system: %s", SDL_GetError ());
		return false;
	}
	SDL_AudioSpec want, have;
	SDL_zero (want);
	want.freq = RATE;
	want.format = AUDIO_F32SYS;
	want.channels = 1;
	want.samples = 1024;
	want.callback = sdl_input;
	/* SDL converts from what the device has. */
	device = SDL_OpenAudioDevice (NULL, 1, &want, &have, 0);
	if (device == 0) {
		snprintf (err, errlen, "No microphone: %s", SDL_GetError ());
		SDL_Quit ();
		return false;
	}
	SDL_PauseAudioDevice (device, 0);
	return true;
}

static void
capture_stop (void)
{
	SDL_CloseAudioDevice (device);
	SDL_Quit ();
}

#endif


/* The model, loaded while recording. */

/* Set by the loader under model_lock, and only read once model_done
   has been seen under it. */
static pthread_mutex_t model_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t model_cond = PTHREAD_COND_INITIALIZER;
static bool model_done, model_started;
static struct whisper_context *ctx;
static char model_error[1024];
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
static char last_log[256];

/* whisper.cpp's messages are kept, not printed: the last error helps
   explain a failure. */
static void
on_log (enum ggml_log_level level, const char *text, void *data)
{
	(void) data;
	if (level != GGML_LOG_LEVEL_ERROR || text == NULL)
		return;
	pthread_mutex_lock (&log_lock);
	snprintf (last_log, sizeof last_log, "%s", text);
	size_t n = strlen (last_log);
	while (n > 0 && (last_log[n - 1] == '\n' || last_log[n - 1] == ' '))
		last_log[--n] = '\0';
	pthread_mutex_unlock (&log_lock);
}

static bool
check_model (const char *path, char *err, size_t errlen)
{
	struct stat st;
	if (stat (path, &st) != 0) {
		snprintf (err, errlen, "No speech model at %s", path);
		return false;
	}
	const char *base = strrchr (path, '/');
	base = base != NULL ? base + 1 : path;
	if (strcmp (base, MODEL_NAME) == 0 && st.st_size != MODEL_SIZE) {
		snprintf (err, errlen, "The speech model %s is damaged (%lld bytes, not %lld); delete it, "
			  "and speech-input downloads it again", path, (long long) st.st_size, MODEL_SIZE);
		return false;
	}
	return true;
}

static void *
load_model (void *arg)
{
	const char *path = arg;
	struct whisper_context_params cp = whisper_context_default_params ();
	cp.use_gpu = true;
	struct whisper_context *c = whisper_init_from_file_with_params (path, cp);
	char err[sizeof model_error] = "";
	if (c == NULL) {
		pthread_mutex_lock (&log_lock);
		snprintf (err, sizeof err, "Cannot load the speech model %s%s%s", path,
			  last_log[0] != '\0' ? ": " : "", last_log);
		pthread_mutex_unlock (&log_lock);
	}
	pthread_mutex_lock (&model_lock);
	ctx = c;
	memcpy (model_error, err, sizeof err);
	model_done = true;
	pthread_cond_signal (&model_cond);
	pthread_mutex_unlock (&model_lock);
	return NULL;
}

static bool
model_loaded (void)
{
	pthread_mutex_lock (&model_lock);
	bool done = model_done;
	pthread_mutex_unlock (&model_lock);
	return done;
}

static struct timespec
deadline_ms (int ms)
{
	struct timespec ts;
	clock_gettime (CLOCK_REALTIME, &ts);
	ts.tv_sec += ms / 1000;
	ts.tv_nsec += (long) (ms % 1000) * 1000000L;
	if (ts.tv_nsec >= 1000000000L) {
		ts.tv_sec++;
		ts.tv_nsec -= 1000000000L;
	}
	return ts;
}

static bool
wait_model (int ms)
{
	pthread_mutex_lock (&model_lock);
	if (!model_done) {
		struct timespec ts = deadline_ms (ms);
		pthread_cond_timedwait (&model_cond, &model_lock, &ts);
	}
	bool done = model_done;
	pthread_mutex_unlock (&model_lock);
	return done;
}


/* What to give the model: nothing at all if no one spoke. */

/* The level of `n' samples, 0 to 100, from -55 dBFS to -5 dBFS. */
static int
level_of (const float *s, size_t n)
{
	if (n == 0)
		return 0;
	double sum = 0;
	for (size_t i = 0; i < n; i++)
		sum += (double) s[i] * s[i];
	double db = 10 * log10 (sum / (double) n + 1e-12);
	double l = (db + 55) * 2;
	return l < 0 ? 0 : l > 100 ? 100 : (int) l;
}

static int
compare_doubles (const void *a, const void *b)
{
	double x = *(const double *) a, y = *(const double *) b;
	return x < y ? -1 : x > y;
}

#define FRAME (RATE / 50)		/* 20 ms */
#define MIN_VOICED_FRAMES 12		/* 240 ms */

/* Find where there is speech in `s': louder than the background noise
   and than -50 dBFS. Returns 0 if there is too little of it, -1 if out
   of memory; else 1, setting the range to keep, with some quiet either
   side. */
static int
find_speech (const float *s, size_t n, size_t *from, size_t *to)
{
	size_t nf = n / FRAME;
	if (nf < MIN_VOICED_FRAMES)
		return 0;
	double *db = malloc (nf * sizeof (double)), *sorted = malloc (nf * sizeof (double));
	if (db == NULL || sorted == NULL) {
		free (db);
		free (sorted);
		return -1;
	}
	for (size_t f = 0; f < nf; f++) {
		double sum = 0;
		for (size_t i = 0; i < FRAME; i++)
			sum += (double) s[f * FRAME + i] * s[f * FRAME + i];
		db[f] = sorted[f] = 10 * log10 (sum / FRAME + 1e-12);
	}
	qsort (sorted, nf, sizeof (double), compare_doubles);
	double floor_db = sorted[nf / 10];
	double thold = floor_db + 9 > -50 ? floor_db + 9 : -50;
	size_t voiced = 0, first = nf, last = 0;
	for (size_t f = 0; f < nf; f++)
		if (db[f] > thold) {
			voiced++;
			if (first == nf)
				first = f;
			last = f;
		}
	/* A recording that is loud all through, with no quiet to measure
	   the noise by, is taken as speech. */
	if (voiced < MIN_VOICED_FRAMES && sorted[nf / 2] > -35) {
		voiced = nf;
		first = 0;
		last = nf - 1;
	}
	free (db);
	free (sorted);
	if (voiced < MIN_VOICED_FRAMES)
		return 0;
	size_t pad = RATE / 2;
	*from = first * FRAME > pad ? first * FRAME - pad : 0;
	*to = (last + 1) * FRAME + pad < n ? (last + 1) * FRAME + pad : n;
	return 1;
}


/* Transcription, in a thread of its own so that the main thread can
   keep the editor informed. */

typedef struct {
	const float *pcm;
	size_t n;
	pthread_mutex_t lock;	/* For progress and done. */
	pthread_cond_t cond;
	int progress;
	bool done, cancelled;
	char *text;		/* Set before done; read after the join. */
	char error[512];
} Job;

static bool
cancelled (void *data)
{
	Job *job = data;
	pthread_mutex_lock (&job->lock);
	bool stop = job->cancelled;
	pthread_mutex_unlock (&job->lock);
	return stop;
}

static void
on_progress (struct whisper_context *c, struct whisper_state *st, int progress, void *data)
{
	(void) c;
	(void) st;
	Job *job = data;
	pthread_mutex_lock (&job->lock);
	job->progress = progress;
	pthread_mutex_unlock (&job->lock);
}

static void
job_finished (Job *job)
{
	pthread_mutex_lock (&job->lock);
	job->done = true;
	pthread_cond_signal (&job->cond);
	pthread_mutex_unlock (&job->lock);
}

/* Wait up to `ms' for the job to finish; returns whether it is done,
   else sets `progress'. */
static bool
job_wait (Job *job, int ms, int *progress)
{
	pthread_mutex_lock (&job->lock);
	if (!job->done) {
		struct timespec ts = deadline_ms (ms);
		pthread_cond_timedwait (&job->cond, &job->lock, &ts);
	}
	bool done = job->done;
	*progress = job->progress;
	pthread_mutex_unlock (&job->lock);
	return done;
}

/* Append `s' to `out', with spaces for control characters and runs of
   blanks made one, keeping to MAX_TEXT bytes and whole characters. */
static void
append_clean (char *out, size_t *len, const char *s)
{
	for (const unsigned char *p = (const unsigned char *) s; *p != '\0'; p++) {
		unsigned char c = *p < ' ' || *p == 0x7f ? ' ' : *p;
		if (c == ' ' && (*len == 0 || out[*len - 1] == ' '))
			continue;
		if (*len + 4 >= MAX_TEXT && (c & 0xc0) != 0x80)
			break;
		out[(*len)++] = (char) c;
	}
	out[*len] = '\0';
}

static void *
transcribe_job (void *arg)
{
	Job *job = arg;
	int threads = ncpus ();

	/* Speak Chinese or English: choose between them only, as short
	   recordings are easily taken for another language. */
	const char *lang = "en";
	char *text = malloc (MAX_TEXT);
	float *probs = calloc ((size_t) whisper_lang_max_id () + 1, sizeof (float));
	if (text == NULL || probs == NULL) {
		free (text);
		free (probs);
		snprintf (job->error, sizeof job->error, "Out of memory transcribing");
		job_finished (job);
		return NULL;
	}
	bool have_mel = whisper_pcm_to_mel (ctx, job->pcm, (int) job->n, threads) == 0;
	if (have_mel &&
	    whisper_lang_auto_detect (ctx, 0, threads, probs) >= 0 &&
	    probs[whisper_lang_id ("zh")] > probs[whisper_lang_id ("en")])
		lang = "zh";
	free (probs);

	struct whisper_full_params p = whisper_full_default_params (WHISPER_SAMPLING_BEAM_SEARCH);
	p.n_threads = threads;
	p.beam_search.beam_size = 5;
	p.language = lang;
	p.detect_language = false;
	p.translate = false;
	p.no_context = true;
	p.no_timestamps = true;
	p.print_special = false;
	p.print_progress = false;
	p.print_realtime = false;
	p.print_timestamps = false;
	p.suppress_nst = true;
	/* Simplified characters, and English words kept in English. */
	if (strcmp (lang, "zh") == 0)
		p.initial_prompt = "以下是普通话的句子，可能夹杂 English 单词。";
	p.progress_callback = on_progress;
	p.progress_callback_user_data = job;
	p.abort_callback = cancelled;
	p.abort_callback_user_data = job;
	/* whisper_full gives no segment for audio it takes for no speech,
	   by its no-speech probability and the confidence of its text
	   (no_speech_thold, logprob_thold); whatever text it gives is kept,
	   however short or familiar. */

	/* Reuse the mel spectrogram and cached first-chunk encoder state
	   from whisper_lang_auto_detect above when have_mel is true. */
	if (whisper_full (ctx, p, have_mel ? NULL : job->pcm, have_mel ? 0 : (int) job->n) != 0) {
		pthread_mutex_lock (&log_lock);
		snprintf (job->error, sizeof job->error, "Transcription failed%s%s",
			  last_log[0] != '\0' ? ": " : "", last_log);
		pthread_mutex_unlock (&log_lock);
		free (text);
		job_finished (job);
		return NULL;
	}

	size_t len = 0;
	text[0] = '\0';
	int nseg = whisper_full_n_segments (ctx);
	for (int i = 0; i < nseg; i++)
		append_clean (text, &len, whisper_full_get_segment_text (ctx, i));
	while (len > 0 && text[len - 1] == ' ')
		text[--len] = '\0';
	size_t lead = strspn (text, " ");
	memmove (text, text + lead, len - lead + 1);
	job->text = text;
	job_finished (job);
	return NULL;
}

/* Wait for the model, tidy the audio and transcribe it. The editor
   ending the session ends this at once, with SIGHUP. */
static int
finish (void)
{
	if (!model_loaded ()) {
		say ("state loading");
		while (!wait_model (TICK_MS))
			if (!say ("progress 0"))
				return 1;
	}
	if (ctx == NULL)
		return fail ("%s", model_error);

	size_t n = samples_recorded (), from, to;
	int found = find_speech (samples, n, &from, &to);
	if (found < 0)
		return fail ("Out of memory");
	if (found == 0)
		return say ("empty") ? 0 : 1;

	/* Quiet microphones are brought up; whisper wants a second at least. */
	size_t len = to - from, padded = len < (size_t) RATE * 3 / 2 ? (size_t) RATE * 3 / 2 : len;
	float *pcm = calloc (padded, sizeof (float));
	if (pcm == NULL)
		return fail ("Out of memory");
	float peak = 0;
	for (size_t i = 0; i < len; i++)
		peak = fabsf (samples[from + i]) > peak ? fabsf (samples[from + i]) : peak;
	float gain = peak > 0 && peak < 0.25f ? 0.5f / peak : 1;
	gain = gain > 10 ? 10 : gain;
	for (size_t i = 0; i < len; i++)
		pcm[i] = samples[from + i] * gain;

	if (!say ("state transcribing")) {
		free (pcm);
		return 1;
	}
	Job job;
	memset (&job, 0, sizeof job);
	job.pcm = pcm;
	job.n = padded;
	pthread_mutex_init (&job.lock, NULL);
	pthread_cond_init (&job.cond, NULL);
	pthread_t th;
	int rc = pthread_create (&th, NULL, transcribe_job, &job);
	if (rc != 0) {
		pthread_cond_destroy (&job.cond);
		pthread_mutex_destroy (&job.lock);
		free (pcm);
		return fail ("Cannot start transcribing: %s", strerror (rc));
	}
	int progress;
	while (!job_wait (&job, TICK_MS, &progress))
		if (!say ("progress %d", progress)) {
			pthread_mutex_lock (&job.lock);
			job.cancelled = true;
			pthread_mutex_unlock (&job.lock);
		}
	pthread_join (th, NULL);
	pthread_cond_destroy (&job.cond);
	pthread_mutex_destroy (&job.lock);
	free (pcm);
	if (job.text == NULL)
		return fail ("%s", job.error);
	bool ok = job.text[0] != '\0' ? say ("text %s", job.text) : say ("empty");
	free (job.text);
	return ok ? 0 : 1;
}

static int
cmd_record (const char *model)
{
	char err[512];
	if (!check_model (model, err, sizeof err))
		return fail ("%s", err);
	nsamples = 0;
	samples = malloc (MAX_SAMPLES * sizeof (float));
	if (samples == NULL)
		return fail ("Out of memory");

	/* SIGUSR1 is for this thread only: the threads started here, and
	   theirs, inherit it blocked. */
	sigset_t usr1;
	sigemptyset (&usr1);
	sigaddset (&usr1, SIGUSR1);
	pthread_sigmask (SIG_BLOCK, &usr1, NULL);

	const char *file = getenv ("XZILE_SPEECH_FILE");
	float *replay = NULL;
	size_t nreplay = 0;
	if (file != NULL && *file != '\0') {
		replay = read_wav (file, &nreplay, err, sizeof err);
		if (replay == NULL)
			return fail ("%s", err);
	} else if (!capture_start (err, sizeof err))
		return fail ("%s", err);

	if (!model_started) {
		pthread_t loader;
		int rc = pthread_create (&loader, NULL, load_model, (void *) model);
		if (rc != 0) {
			if (replay == NULL)
				capture_stop ();
			free (replay);
			return fail ("Cannot start loading the speech model: %s", strerror (rc));
		}
		pthread_detach (loader);
		model_started = true;
	}
	pthread_sigmask (SIG_UNBLOCK, &usr1, NULL);

	bool connected = say ("state recording");
	int64_t start = now_ms ();
	size_t seen = 0;
	bool told_ready = false, told_silent = false, nonzero = false;
	for (int tick = 1; connected && !stop_requested; tick++) {
		int64_t wait = start + (int64_t) tick * LEVEL_MS - now_ms ();
		if (wait > 0)
			sleep_ms ((int) wait);
		if (replay != NULL) {
			size_t want = (size_t) (now_ms () - start) * (RATE / 1000);
			size_t have = samples_recorded ();
			if (want > nreplay)
				want = nreplay;
			if (want > have)
				append_samples (replay + have, want - have);
		}
		size_t n = samples_recorded ();
		for (size_t i = seen; i < n && !nonzero; i++)
			nonzero = samples[i] != 0;
		/* The last 50 ms, whatever the capture delivered meanwhile. */
		size_t window = RATE * LEVEL_MS / 1000, from = n > window ? n - window : 0;
		connected = say ("level %d %ld", level_of (samples + from, n - from), (long) (n / (RATE / 1000)));
		seen = n;
		if (!told_ready && model_loaded ()) {
			told_ready = true;
			if (ctx != NULL)
				say ("ready");
		}
		/* macOS records silence when it is not allowed to listen. */
		if (!nonzero && !told_silent && now_ms () - start > 1500) {
			told_silent = true;
			say ("silent");
		}
		if (n >= MAX_SAMPLES) {
			say ("limit");
			break;
		}
		if (replay != NULL && n >= nreplay)
			break;
	}
	if (replay == NULL)
		capture_stop ();
	free (replay);
	int status = connected ? finish () : 1;
	if (model_loaded () && ctx == NULL)
		model_started = model_done = false;
	return status;
}

static int
cmd_transcribe (const char *model, const char *wav)
{
	char err[512];
	if (!check_model (model, err, sizeof err))
		return fail ("%s", err);
	size_t n;
	float *pcm = read_wav (wav, &n, err, sizeof err);
	if (pcm == NULL)
		return fail ("%s", err);
	if (n > MAX_SAMPLES)
		n = MAX_SAMPLES;
	samples = pcm;
	nsamples = n;
	say ("state loading");
	load_model ((void *) model);
	int status = finish ();
	whisper_free (ctx);
	return status;
}


/* SHA-256 (FIPS 180-4), to verify the download. */

typedef struct {
	uint32_t h[8];
	uint64_t len;
	unsigned char buf[64];
	size_t n;
} Sha256;

static const uint32_t sha_k[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
	0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
	0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
	0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
	0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
	0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
	0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void
sha256_block (Sha256 *s, const unsigned char *p)
{
	uint32_t w[64], a, b, c, d, e, f, g, h;
	for (int i = 0; i < 16; i++)
		w[i] = (uint32_t) p[4 * i] << 24 | (uint32_t) p[4 * i + 1] << 16 | (uint32_t) p[4 * i + 2] << 8 | p[4 * i + 3];
	for (int i = 16; i < 64; i++) {
		uint32_t s0 = ROR (w[i - 15], 7) ^ ROR (w[i - 15], 18) ^ (w[i - 15] >> 3);
		uint32_t s1 = ROR (w[i - 2], 17) ^ ROR (w[i - 2], 19) ^ (w[i - 2] >> 10);
		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
	for (int i = 0; i < 64; i++) {
		uint32_t t1 = h + (ROR (e, 6) ^ ROR (e, 11) ^ ROR (e, 25)) + ((e & f) ^ (~e & g)) + sha_k[i] + w[i];
		uint32_t t2 = (ROR (a, 2) ^ ROR (a, 13) ^ ROR (a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
		h = g, g = f, f = e, e = d + t1, d = c, c = b, b = a, a = t1 + t2;
	}
	s->h[0] += a, s->h[1] += b, s->h[2] += c, s->h[3] += d;
	s->h[4] += e, s->h[5] += f, s->h[6] += g, s->h[7] += h;
}

static void
sha256_init (Sha256 *s)
{
	static const uint32_t h0[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
					0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
	memcpy (s->h, h0, sizeof h0);
	s->len = 0;
	s->n = 0;
}

static void
sha256_update (Sha256 *s, const unsigned char *p, size_t n)
{
	s->len += n;
	while (n > 0) {
		if (s->n == 0 && n >= 64) {
			sha256_block (s, p);
			p += 64;
			n -= 64;
			continue;
		}
		size_t k = 64 - s->n < n ? 64 - s->n : n;
		memcpy (s->buf + s->n, p, k);
		s->n += k;
		p += k;
		n -= k;
		if (s->n == 64) {
			sha256_block (s, s->buf);
			s->n = 0;
		}
	}
}

static void
sha256_hex (Sha256 *s, char out[65])
{
	uint64_t bits = s->len * 8;
	unsigned char pad = 0x80, zero = 0, len[8];
	sha256_update (s, &pad, 1);
	while (s->n != 56)
		sha256_update (s, &zero, 1);
	for (int i = 0; i < 8; i++)
		len[i] = (unsigned char) (bits >> (56 - 8 * i));
	sha256_update (s, len, 8);
	for (int i = 0; i < 8; i++)
		snprintf (out + 8 * i, 9, "%08x", (unsigned) s->h[i]);
}


/* The download. */

extern char **environ;

static const char *part_path;
static pid_t curl_pid;

static void
download_cleanup (void)
{
	if (curl_pid > 0) {
		kill (curl_pid, SIGTERM);
		waitpid (curl_pid, NULL, 0);
		curl_pid = 0;
	}
	if (part_path != NULL)
		unlink (part_path);
}

/* Make the directories down to `dir', private to the user. */
static bool
make_dirs (const char *dir)
{
	char *p = strdup (dir);
	if (p == NULL) {
		errno = ENOMEM;
		return false;
	}
	for (char *s = p + 1;; s++) {
		bool end = *s == '\0';
		if (*s == '/' || end) {
			*s = '\0';
			if (mkdir (p, 0700) != 0 && errno != EEXIST) {
				free (p);
				return false;
			}
			if (end)
				break;
			*s = '/';
		}
	}
	free (p);
	return true;
}

static int
download_failed (const char *fmt, const char *arg)
{
	download_cleanup ();
	return fail (fmt, arg);
}

/* Check the download, and get it onto the disk before it is renamed:
   open for writing, as fsync may need on some systems. */
static int
verify (const char *path, int64_t size)
{
	say ("state verifying");
	int fd = open (path, O_RDWR);
	if (fd < 0)
		return download_failed ("Cannot read the download: %s", strerror (errno));
	Sha256 s;
	sha256_init (&s);
	static unsigned char buf[1 << 20];
	int64_t done = 0, last = now_ms ();
	ssize_t r;
	while ((r = read (fd, buf, sizeof buf)) > 0) {
		sha256_update (&s, buf, (size_t) r);
		done += r;
		if (quit_requested) {
			close (fd);
			download_cleanup ();
			return 1;
		}
		if (now_ms () - last >= TICK_MS) {
			last = now_ms ();
			if (!say ("progress %d", (int) (done * 100 / size)))
				quit_requested = 1;
		}
	}
	if (r < 0) {
		close (fd);
		return download_failed ("Cannot read the download: %s", strerror (errno));
	}
	if (fsync (fd) != 0) {
		close (fd);
		return download_failed ("Cannot save the download: %s", strerror (errno));
	}
	close (fd);
	char hex[65];
	sha256_hex (&s, hex);
	if (strcmp (hex, MODEL_SHA256) != 0)
		return download_failed ("The download is corrupt (SHA-256 %s); try again", hex);
	return 0;
}

static int
cmd_download (const char *model)
{
	/* The editor going away stops us as a signal would. */
	signal (SIGPIPE, SIG_IGN);
	struct sigaction sa;
	memset (&sa, 0, sizeof sa);
	sa.sa_handler = on_quit;
	sigaction (SIGHUP, &sa, NULL);
	sigaction (SIGTERM, &sa, NULL);
	sigaction (SIGINT, &sa, NULL);

	char *dir = strdup (model);
	if (dir == NULL)
		return fail ("Out of memory");
	char *slash = strrchr (dir, '/');
	if (slash == NULL || slash == dir)
		return fail ("The model file must be an absolute path: %s", model);
	*slash = '\0';
	if (!make_dirs (dir))
		return fail ("Cannot make %s: %s", dir, strerror (errno));
	struct statvfs vfs;
	if (statvfs (dir, &vfs) == 0 &&
	    (long double) vfs.f_bavail * vfs.f_frsize < (long double) MODEL_SIZE + (64 << 20))
		return fail ("Not enough room in %s for the speech model (1.6 GB)", dir);

	/* One download at a time, whatever starts it. The lock file stays:
	   were it removed, a download waiting to lock it would lock a file
	   that a third could no longer find, and make one of its own. */
	size_t n = strlen (model);
	char *lock = malloc (n + 6), *part = malloc (n + 6);
	if (lock == NULL || part == NULL)
		return fail ("Out of memory");
	snprintf (lock, n + 6, "%s.lock", model);
	snprintf (part, n + 6, "%s.part", model);
	int lock_fd = open (lock, O_WRONLY | O_CREAT, 0600);
	if (lock_fd < 0)
		return fail ("Cannot make %s: %s", lock, strerror (errno));
	struct flock fl;
	memset (&fl, 0, sizeof fl);
	fl.l_type = F_WRLCK;
	fl.l_whence = SEEK_SET;
	if (fcntl (lock_fd, F_SETLK, &fl) != 0)
		return fail ("Another download of %s is running", model);
	/* Perhaps by one that held the lock until just now. */
	struct stat st;
	if (stat (model, &st) == 0 && st.st_size == MODEL_SIZE) {
		close (lock_fd);
		return say ("done") ? 0 : 1;
	}
	part_path = part;
	unlink (part);

	say ("state downloading");
	const char *argv[] = { "curl", "--fail", "--location", "--silent", "--show-error",
			       "--retry", "3", "--connect-timeout", "30", "--output", part, MODEL_URL, NULL };
	int rc = posix_spawnp (&curl_pid, "curl", NULL, NULL, (char *const *) argv, environ);
	if (rc != 0) {
		curl_pid = 0;
		return download_failed ("Cannot run curl, which downloads the model: %s", strerror (rc));
	}
	int status = 0;
	while (!quit_requested) {
		pid_t w = waitpid (curl_pid, &status, WNOHANG);
		if (w == curl_pid) {
			curl_pid = 0;
			break;
		}
		long long have = stat (part, &st) == 0 ? (long long) st.st_size : 0;
		if (!say ("bytes %lld %lld", have, MODEL_SIZE) ||
		    !say ("progress %d", (int) (have * 100 / MODEL_SIZE))) {
			quit_requested = 1;
			break;
		}
		sleep_ms (TICK_MS * 2);
	}
	if (quit_requested) {
		download_cleanup ();
		return 1;
	}
	if (!WIFEXITED (status) || WEXITSTATUS (status) != 0) {
		char code[32];
		snprintf (code, sizeof code, "%d", WIFEXITED (status) ? WEXITSTATUS (status) : -1);
		return download_failed ("The download failed (curl exit code %s)", code);
	}
	if (stat (part, &st) != 0 || st.st_size != MODEL_SIZE)
		return download_failed ("The download is incomplete; try again%s", "");
	if (verify (part, MODEL_SIZE) != 0)
		return 1;
	if (rename (part, model) != 0)
		return download_failed ("Cannot rename the download: %s", strerror (errno));
	part_path = NULL;
	/* The rename onto the disk too, where the system allows fsync on a
	   directory; nothing is lost where it does not. */
	int dfd = open (dir, O_RDONLY);
	if (dfd >= 0) {
		fsync (dfd);
		close (dfd);
	}
	close (lock_fd);
	say ("done");
	return 0;
}

/* The socket stays available to SSH even after the model is evicted.
   A disconnected session may leave its loader running for the next. */
static int
serve (const char *model)
{
	signal (SIGPIPE, SIG_IGN);
	for (;;) {
		struct pollfd p = { listener, POLLIN, 0 };
		int rc = poll (&p, 1, model_started ? 600000 : -1);
		if (rc < 0) {
			if (errno == EINTR)
				continue;
			return fail ("Speech service: %s", strerror (errno));
		}
		if (rc == 0) {
			if (model_loaded ()) {
				if (ctx != NULL)
					whisper_free (ctx);
				ctx = NULL;
				model_started = model_done = false;
			}
			continue;
		}
		int fd = accept (listener, NULL, NULL);
		if (fd < 0)
			return fail ("Cannot accept speech client: %s", strerror (errno));
		struct timeval timeout = { 5, 0 };
		setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
		setsockopt (fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
		char cmd;
		if (write (fd, "?", 1) != 1 || read (fd, &cmd, 1) != 1 || cmd != 'R' ||
		    (client = fdopen (fd, "w")) == NULL) {
			close (fd);
			continue;
		}
		stop_requested = 0;
		int status = cmd_record (model);
		free (samples);
		samples = NULL;
		fputc (status, client);
		fclose (client);
		client = NULL;
	}
}

/* Only the lock owner may remove a stale socket. Bind before detaching
   so that `start' returning means SSH can already connect. */
static int
service (const char *program, const char *model, bool foreground, bool record)
{
	const char *home = getenv ("HOME");
	if (home == NULL || *home != '/')
		return fail ("Speech service needs an absolute HOME");
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	char dir[sizeof addr.sun_path], lock[sizeof addr.sun_path], path[sizeof addr.sun_path + 64];
	if (snprintf (addr.sun_path, sizeof addr.sun_path, "%s/.xzile.d/speech/service.sock", home) >= (int) sizeof addr.sun_path)
		return fail ("Speech socket path too long");
	snprintf (dir, sizeof dir, "%s/.xzile.d/speech", home);
	snprintf (path, sizeof path, "%s/" MODEL_NAME, dir);
	if (model == NULL)
		model = path;
	char err[512];
	if (!check_model (model, err, sizeof err))
		return fail ("%s", err);
	struct stat st;
	if (stat (dir, &st) != 0 || st.st_uid != getuid () || (st.st_mode & 0077) != 0)
		return fail ("Speech service needs a private directory (chmod 700 %s)", dir);
	snprintf (lock, sizeof lock, "%s/.xzile.d/speech/service.lock", home);
	int token = open (lock, O_CREAT | O_RDWR | O_NOFOLLOW, 0600);
	if (token < 0)
		return fail ("Cannot open speech lock: %s", strerror (errno));
	if (flock (token, LOCK_EX | LOCK_NB) != 0) {
		if (errno != EWOULDBLOCK || foreground)
			return fail ("Cannot lock speech service: %s", strerror (errno));
		/* Another starter may not have bound yet. */
		for (int i = 0; i < 100 && lstat (addr.sun_path, &st) != 0; i++)
			sleep_ms (10);
	} else {
		umask (0077);
		if (lstat (addr.sun_path, &st) == 0 && S_ISSOCK (st.st_mode))
			unlink (addr.sun_path);
		listener = socket (AF_UNIX, SOCK_STREAM, 0);
		if (listener < 0 || bind (listener, (struct sockaddr *) &addr, sizeof addr) != 0 || listen (listener, 8) != 0)
			return fail ("Cannot listen for speech clients: %s", strerror (errno));
		if (foreground)
			return serve (model);
		/* Re-exec before using AudioQueue or Metal in the child. The
		   lock survives exec, and stdin carries the listening socket. */
		pid_t pid = fork ();
		if (pid < 0)
			return fail ("Cannot start speech service: %s", strerror (errno));
		if (pid == 0) {
			int null = open ("/dev/null", O_RDWR);
			if (setsid () < 0 || dup2 (listener, 0) < 0 || dup2 (null, 1) < 0 || dup2 (null, 2) < 0)
				_exit (1);
			close (null);
			close (listener);
			execlp (program, program, "--serve-stdin", model, (char *) NULL);
			_exit (1);
		}
		close (listener);
	}
	close (token);
	return record ? speech_connect (addr.sun_path, 'R') : 0;
}

static int
usage (void)
{
	fprintf (stderr, "Usage: xzile-speech record MODEL\n"
		 "       xzile-speech start\n"
		 "       xzile-speech serve MODEL\n"
		 "       xzile-speech transcribe MODEL FILE.wav\n"
		 "       xzile-speech download MODEL\n"
		 "       xzile-speech --version\n");
	return 2;
}

int
main (int argc, char **argv)
{
	if (argc == 2 && strcmp (argv[1], "--version") == 0) {
		printf ("xzile-speech %s, whisper.cpp %s, %s\n", VERSION, WHISPER_CPP_VERSION, MODEL_NAME);
		return 0;
	}
	whisper_log_set (on_log, NULL);
	signal (SIGUSR1, on_stop);
	if (argc == 2 && strcmp (argv[1], "start") == 0)
		return service (argv[0], NULL, false, false);
	if (argc < 3)
		return usage ();
	if (strcmp (argv[1], "serve") == 0 && argc == 3)
		return service (argv[0], argv[2], true, false);
	if (strcmp (argv[1], "--serve-stdin") == 0 && argc == 3) {
		listener = STDIN_FILENO;
		return serve (argv[2]);
	}
	if (strcmp (argv[1], "record") == 0 && argc == 3) {
#ifdef __APPLE__
		if (getenv ("XZILE_SPEECH_FILE") == NULL)
			return service (argv[0], argv[2], false, true);
#endif
		int status = cmd_record (argv[2]);
		if (model_loaded () && ctx != NULL)
			whisper_free (ctx);
		free (samples);
		return status;
	}
	if (strcmp (argv[1], "transcribe") == 0 && argc == 4)
		return cmd_transcribe (argv[2], argv[3]);
	if (strcmp (argv[1], "download") == 0 && argc == 3)
		return cmd_download (argv[2]);
	return usage ();
}
