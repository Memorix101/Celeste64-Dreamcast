// Dreamcast audio (KallistiOS, AICA). Same interface as the 3DS version (audio_3ds.cpp.txt).
//
// Everything is Yamaha ADPCM (tools/audio.py: DATA_ROOT/audio/{music,sfx}/*.wav, events.txt), which
// the AICA decodes itself: no CPU time goes into decoding.
//  - short sound effects: loaded into sound RAM at Init (snd_sfx), one AICA channel per sound;
//    3D sounds get their volume and pan updated every frame
//  - music: stereo stream (snd_stream 0) read from the disc through a RAM ring buffer, in large
//    reads, so the drive seeks rarely. The .adp files (tools/audio.py) put the data on a sector
//    boundary, so every read is a multi-sector DMA straight into the aligned ring (the thread
//    sleeps meanwhile; unaligned reads would copy sector by sector through the CD cache)
//  - long sounds (an AICA channel plays at most 65534 samples: the ambience loop, dialog voices):
//    loaded whole into main RAM and streamed from there (snd_streams 1..3), so they never compete
//    with the music for the drive
// An audio thread feeds the streams, loads long sounds and runs the stream commands; the game
// thread only queues requests and plays the short effects directly.
#include "audio.h"
#include "platform.h"
#include <kos.h>
#include <dc/sound/sound.h>
#include <dc/sound/sfxmgr.h>
#include <dc/sound/stream.h>
#include <dc/sound/aica_comm.h>
#include <dc/g2bus.h>
#include <kos/thread.h>
#include <kos/mutex.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <map>
#include <string>
#include <vector>

void logf_(const char* fmt, ...);

namespace Audio
{
	// ---------------------------------------------------------------- files
	struct WavInfo { int rate = 0, channels = 0, format = 0; long dataAt = 0; u32 dataBytes = 0; };

	// RIFF header of an ffmpeg adpcm_yamaha WAV: "fmt " and "data" chunks
	static bool readWav(FILE* f, WavInfo& w)
	{
		u8 h[12];
		if (fread(h, 1, 12, f) != 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) return false;
		for (;;)
		{
			u8 ch[8];
			if (fread(ch, 1, 8, f) != 8) return false;
			u32 size = ch[4] | ch[5] << 8 | ch[6] << 16 | (u32)ch[7] << 24;
			long next = ftell(f) + (long)((size + 1) & ~1u);
			if (!memcmp(ch, "fmt ", 4))
			{
				u8 fmt[16];
				if (size < 16 || fread(fmt, 1, 16, f) != 16) return false;
				w.format = fmt[0] | fmt[1] << 8;
				w.channels = fmt[2] | fmt[3] << 8;
				w.rate = fmt[4] | fmt[5] << 8 | fmt[6] << 16 | fmt[7] << 24;
			}
			else if (!memcmp(ch, "data", 4))
			{
				w.dataAt = ftell(f);
				w.dataBytes = size;
				return w.channels > 0 && w.rate > 0;
			}
			fseek(f, next, SEEK_SET);   // fact, LIST, ... (and the rest of a longer fmt chunk)
		}
	}

	static std::string sfxPath(const std::string& name) { return DATA_ROOT "audio/sfx/" + name + ".wav"; }
	static std::string musicPath(const std::string& name) { return DATA_ROOT "audio/music/" + name + ".adp"; }

	// ---------------------------------------------------------------- samples
	static constexpr u32 MaxChannelSamples = 65534;   // snd_sfx / AICA channel length limit
	enum class State : u8 { Unknown, Short, Long, Loading, Ready, Failed };
	struct Sample
	{
		volatile State state = State::Unknown;
		sfxhnd_t sfx = SFXHND_INVALID;   // short: in sound RAM
		u8* data = nullptr;              // long: ADPCM in main RAM (32-byte aligned, padded)
		u32 bytes = 0, frames = 0;
		int rate = 22050, channels = 1;
	};
	struct Event { bool loop = false; float volume = 1; std::vector<std::string> samples; };

	static bool available;
	static char status[96] = "not started";
	static std::map<std::string, Event> events;
	static std::map<std::string, Sample> samples;   // std::map: addresses stay valid on insertion
	static mutex_t lock = MUTEX_INITIALIZER;        // samples map, command queue, long sounds

	static Vec3 listenerPos, listenerForward(0, 1, 0);
	static float sfxVolume = 1, musicVolume = 1;

	// looks the sample up (game thread): its header decides whether it is short or long
	static Sample* lookup(const std::string& name)
	{
		mutex_lock(&lock);
		Sample& s = samples[name];
		mutex_unlock(&lock);
		if (s.state != State::Unknown) return &s;
		FILE* f = fopen(sfxPath(name).c_str(), "rb");
		WavInfo w;
		if (!f || !readWav(f, w))
		{
			if (f) fclose(f);
			s.state = State::Failed;
			return &s;
		}
		fclose(f);
		s.rate = w.rate;
		s.channels = w.channels;
		s.bytes = w.dataBytes;
		s.frames = w.dataBytes * 2 / w.channels;
		s.state = (s.frames <= MaxChannelSamples && w.channels == 1) ? State::Short : State::Long;
		return &s;
	}

	// short samples go into sound RAM right away (at Init, for every event)
	static void loadShort(Sample& s, const std::string& name)
	{
		if (s.state != State::Short || s.sfx != SFXHND_INVALID) return;
		s.sfx = snd_sfx_load(sfxPath(name).c_str());
		if (s.sfx == SFXHND_INVALID)
		{
			logf_("audio: could not load %s (sound RAM full?)\n", name.c_str());
			s.state = State::Failed;
		}
	}

	// long samples: read into main RAM by the audio thread
	static bool loadLong(Sample& s, const std::string& name)
	{
		FILE* f = fopen(sfxPath(name).c_str(), "rb");
		WavInfo w;
		if (!f || !readWav(f, w)) { if (f) fclose(f); return false; }
		u8* data = (u8*)memalign(32, w.dataBytes + 64);
		if (!data) { fclose(f); return false; }
		size_t got = fread(data, 1, w.dataBytes, f);
		fclose(f);
		memset(data + got, 0, w.dataBytes + 64 - got);
		s.data = data;
		s.bytes = (u32)got;
		return true;
	}

	// ---------------------------------------------------------------- short effects (AICA channels)
	// each voice slot owns one AICA channel, reserved at Init (snd_sfx's own round-robin choice
	// doesn't know about looping sounds and would cut them off)
	struct Voice
	{
		int handle = 0, chn = -1;
		u64 endMicros = 0;     // 0 = loops
		bool positional = false;
		Vec3 position;
		float volume = 1;
		int vol = -1, pan = -1;   // last values sent
	};
	static constexpr int MaxVoices = 48;
	static Voice voices[MaxVoices];
	static int nextHandle = 1;

	static void mixFor(bool positional, Vec3 position, float volume, int& vol, int& pan)
	{
		float v = volume * sfxVolume, p = 0;
		if (positional)
		{
			// rough FMOD 3D event attenuation: full up to 40, silent from 400
			Vec3 d = position - listenerPos;
			float dist = d.Length();
			v *= Calc::ClampedMap(dist, 40, 400, 1, 0);
			Vec3 right = Cross(listenerForward, Vec3::UnitZ()).Normalized();
			if (dist > 1) p = Dot(d / dist, right) * 0.6f;
		}
		vol = (int)(Calc::Clamp(v, 0, 1) * 255);
		pan = (int)(128 + p * 127);
	}

	// volume and pan of a playing channel (snd_sfx has no call for it)
	static void channelMix(int chn, int vol, int pan)
	{
		AICA_CMDSTR_CHANNEL(tmp, cmd, chan);
		cmd->cmd = AICA_CMD_CHAN;
		cmd->timestamp = 0;
		cmd->size = AICA_CMDSTR_CHANNEL_SIZE;
		cmd->cmd_id = chn;
		chan->cmd = AICA_CH_CMD_UPDATE | AICA_CH_UPDATE_SET_VOL | AICA_CH_UPDATE_SET_PAN;
		chan->vol = vol;
		chan->pan = pan;
		snd_sh4_to_aica(tmp, cmd->size);
	}

	static bool voiceActive(const Voice& v)
	{
		return v.handle && (v.endMicros == 0 || NowMicros() < v.endMicros);
	}

	static int playShort(Sample& s, float volume, bool loop, const Vec3* position)
	{
		if (s.sfx == SFXHND_INVALID) return 0;
		Voice* slot = nullptr;
		for (Voice& v : voices)
			if (v.chn >= 0 && !voiceActive(v)) { slot = &v; break; }
		if (!slot) return 0;
		Voice v;
		v.chn = slot->chn;
		v.positional = position != nullptr;
		if (position) v.position = *position;
		v.volume = volume;
		mixFor(v.positional, v.position, volume, v.vol, v.pan);
		sfx_play_data_t d = {};
		d.chn = v.chn;
		d.idx = s.sfx;
		d.vol = v.vol;
		d.pan = v.pan;
		d.loop = loop;
		if (snd_sfx_play_ex(&d) < 0) return 0;
		v.endMicros = loop ? 0 : NowMicros() + (u64)s.frames * 1000000 / s.rate + 20000;
		v.handle = nextHandle++;
		*slot = v;
		return v.handle;
	}

	static Voice* findVoice(int handle)
	{
		if (handle <= 0) return nullptr;
		for (Voice& v : voices)
			if (v.handle == handle) return &v;
		return nullptr;
	}

	// ---------------------------------------------------------------- streams
	// 0 = music, 1..3 = long sounds. Everything below runs on the audio thread, except where noted
	static constexpr int NumLong = 3;
	static constexpr int StreamBuf = SND_STREAM_BUFFER_MAX_ADPCM & ~31;
	static snd_stream_hnd_t streamHnd[1 + NumLong] = { SND_STREAM_INVALID, SND_STREAM_INVALID, SND_STREAM_INVALID,
		SND_STREAM_INVALID };

	// -- music: ring buffer filled from the disc in 32 KB reads
	static constexpr u32 RingChunk = 32 * 1024, RingSize = 8 * RingChunk;
	static constexpr u32 MusicDataAt = 2048;   // .adp: one header sector, then the data
	static u8* ring;
	static u32 ringRead, ringFill;   // bytes: read position, bytes available
	static file_t musicFile = FILEHND_INVALID;
	static u32 musicRate, musicChannels, musicBytes;
	static u32 musicLeft;            // bytes left before the loop point (end of the data)
	static bool musicPlaying;
	static std::string musicName;    // what is playing (audio thread)

	static void refillMusic()
	{
		while (musicFile != FILEHND_INVALID && ringFill + RingChunk <= RingSize)
		{
			const u32 writeAt = (ringRead + ringFill) % RingSize;   // chunk aligned
			u32 got = 0;
			while (got < RingChunk)
			{
				if (!musicLeft)
				{
					// end of the track: the music events loop (the data is padded to 32 bytes, so
					// the next read still lands on an aligned address)
					fs_seek(musicFile, MusicDataAt, SEEK_SET);
					musicLeft = musicBytes;
				}
				u32 want = RingChunk - got;
				if (want > musicLeft) want = musicLeft;
				ssize_t n = fs_read(musicFile, ring + writeAt + got, want);
				if (n <= 0) { memset(ring + writeAt + got, 0, RingChunk - got); got = RingChunk; break; }
				got += (u32)n;
				musicLeft -= (u32)n;
			}
			ringFill += RingChunk;
		}
	}

	static u32 diagShort, diagCalls, diagMinFill = ~0u, diagPollErr;
	static int diagLastErr;

	static void* musicCallback(snd_stream_hnd_t, int req, int* got)
	{
		diagCalls++;
		if ((u32)req > ringFill) diagShort++;
		if (ringFill < diagMinFill) diagMinFill = ringFill;
		u32 n = (u32)req;
		if (n > ringFill) n = ringFill;
		if (n > RingSize - ringRead) n = RingSize - ringRead;   // contiguous
		n &= ~7u;
		*got = (int)n;
		if (!n) return nullptr;
		void* p = ring + ringRead;
		ringRead = (ringRead + n) % RingSize;
		ringFill -= n;
		return p;
	}

	static void stopMusic()
	{
		if (musicPlaying) snd_stream_stop(streamHnd[0]);
		musicPlaying = false;
		if (musicFile != FILEHND_INVALID) fs_close(musicFile);
		musicFile = FILEHND_INVALID;
		ringRead = ringFill = 0;
	}

	static void startMusic(const std::string& name)
	{
		// the same track again (the title asks for its music on every Enter): it keeps playing,
		// like FMOD's music event
		if (musicPlaying && name == musicName) return;
		stopMusic();
		musicName.clear();
		if (name.empty()) return;
		musicFile = fs_open(musicPath(name).c_str(), O_RDONLY);
		u32 hdr[4] = {};
		if (musicFile == FILEHND_INVALID || fs_read(musicFile, hdr, sizeof(hdr)) != sizeof(hdr) ||
			memcmp(hdr, "C64S", 4) != 0 || !hdr[1] || !hdr[2])
		{
			logf_("audio: no music %s\n", name.c_str());
			if (musicFile != FILEHND_INVALID) fs_close(musicFile);
			musicFile = FILEHND_INVALID;
			return;
		}
		musicRate = hdr[1];
		musicChannels = hdr[2];
		musicBytes = hdr[3];
		fs_seek(musicFile, MusicDataAt, SEEK_SET);
		musicLeft = musicBytes;
		refillMusic();
		snd_stream_start_adpcm(streamHnd[0], musicRate, musicChannels == 2);
		musicName = name;
		snd_stream_volume(streamHnd[0], (int)(musicVolume * 255));
		musicPlaying = true;
	}

	// -- long sounds from main RAM
	struct LongSound
	{
		int handle = 0;          // 0 = free
		Sample* sample = nullptr;
		u32 pos = 0;
		bool loop = false, started = false;
		volatile bool done = false;
		u64 doneAt = 0;          // when the data ran out (what is still buffered plays on)
		float volume = 1;
		int vol = -1;
	};
	static LongSound longs[NumLong];

	static void* longCallback(snd_stream_hnd_t hnd, int req, int* got)
	{
		LongSound& l = *(LongSound*)snd_stream_get_userdata(hnd);
		const Sample& s = *l.sample;
		if (l.pos >= s.bytes)
		{
			if (!l.loop) { l.done = true; *got = 0; return nullptr; }
			l.pos = 0;
		}
		u32 n = (u32)req;
		if (n > s.bytes - l.pos) n = s.bytes - l.pos;
		n = (n + 7) & ~7u;   // the buffer is padded
		*got = (int)n;
		void* p = s.data + l.pos;
		l.pos += n;
		return p;
	}

	// -- requests from the game thread
	enum class Cmd : u8 { Music, StartLong, StopLong, Load };
	struct Request { Cmd cmd; std::string name; int handle; float volume; bool loop; };
	static std::vector<Request> requests;
	static kthread_t* thread;
	static volatile bool quit;

	static void push(Request r)
	{
		mutex_lock(&lock);
		requests.push_back(std::move(r));
		mutex_unlock(&lock);
	}

	static bool ensureLoaded(const std::string& name)
	{
		mutex_lock(&lock);
		Sample& s = samples[name];
		mutex_unlock(&lock);
		if (s.state == State::Ready) return true;
		if (s.state != State::Long && s.state != State::Loading) return false;
		if (loadLong(s, name)) { s.state = State::Ready; return true; }
		s.state = State::Failed;
		return false;
	}

	static void startLong(const Request& r)
	{
		if (!ensureLoaded(r.name)) return;
		mutex_lock(&lock);
		Sample* s = &samples[r.name];
		mutex_unlock(&lock);
		// the slot was reserved by the game thread (handle); find it
		for (int i = 0; i < NumLong; i++)
		{
			LongSound& l = longs[i];
			if (l.handle != r.handle) continue;
			l.sample = s;
			l.pos = 0;
			l.loop = r.loop;
			l.done = false;
			l.doneAt = 0;
			l.volume = r.volume;
			l.vol = (int)(Calc::Clamp(r.volume * sfxVolume, 0, 1) * 255);
			snd_stream_start_adpcm(streamHnd[1 + i], s->rate, s->channels == 2);
			snd_stream_volume(streamHnd[1 + i], l.vol);
			l.started = true;
			return;
		}
	}

	static void stopLong(int i)
	{
		LongSound& l = longs[i];
		if (l.started) snd_stream_stop(streamHnd[1 + i]);
		l.started = false;
		l.handle = 0;
	}

	// time the audio thread spends working (BENCH): reading the disc, polling streams
	u64 busyMicros[3];   // requests, music (poll + disc), long sounds

	static void* audioThread(void*)
	{
		while (!quit)
		{
			const u64 w0 = NowMicros();
			mutex_lock(&lock);
			std::vector<Request> todo;
			todo.swap(requests);
			mutex_unlock(&lock);
			for (const Request& r : todo)
			{
				switch (r.cmd)
				{
				case Cmd::Music: startMusic(r.name); break;
				case Cmd::StartLong: startLong(r); break;
				case Cmd::StopLong:
					for (int i = 0; i < NumLong; i++)
						if (longs[i].handle == r.handle) stopLong(i);
					break;
				case Cmd::Load: ensureLoaded(r.name); break;
				}
			}
			const u64 w1 = NowMicros();
			if (musicPlaying)
			{
				const int r = snd_stream_poll(streamHnd[0]);
				if (r < 0) { diagPollErr++; diagLastErr = r; }
				refillMusic();
			}
#if defined(BENCH) || defined(AUTOPLAY)
			static u64 lastDiag;
			if (NowMicros() - lastDiag > 3000000)
			{
				lastDiag = NowMicros();
				logf_("audio diag: music '%s' playing %d calls %lu short %lu minFill %lu KB pollErr %lu (last %d) left %lu KB\n",
					musicName.c_str(), (int)musicPlaying, diagCalls, diagShort, diagMinFill / 1024, diagPollErr, diagLastErr, musicLeft / 1024);
				for (int i = 0; i < NumLong; i++)
					logf_("audio diag: long %d handle %d started %d done %d pos %lu/%lu\n", i, longs[i].handle,
						longs[i].started, longs[i].done, longs[i].pos, longs[i].sample ? longs[i].sample->bytes : 0);
				{
					// AICA channel registers: +0 bit 14 = key on (playing), +0x28 bits 15:8 = attenuation (TL)
					char line[256];
					int at = 0;
					for (int ch = 0; ch < 12; ch++)
					{
						const u32 base = 0xa0700000 + ch * 0x80;
						const u32 r0 = g2_read_32(base), r28 = g2_read_32(base + 0x28);
						at += snprintf(line + at, sizeof(line) - at, " %d:%c%02lx", ch, (r0 & 0x4000) ? 'P' : '-', (r28 >> 8) & 0xFF);
					}
					logf_("audio diag: chans%s\n", line);
				}
				diagMinFill = ~0u;
			}
#endif
			const u64 w2 = NowMicros();
			for (int i = 0; i < NumLong; i++)
			{
				LongSound& l = longs[i];
				if (!l.started) continue;
				if (l.done)
				{
					// out of data: the AICA buffer still holds up to StreamBuf bytes; stop once played
					const Sample& s = *l.sample;
					if (!l.doneAt) l.doneAt = NowMicros();
					const u64 drain = (u64)StreamBuf * 2 / s.channels * 1000000 / s.rate;
					if (NowMicros() - l.doneAt > drain) stopLong(i);
					else snd_stream_poll(streamHnd[1 + i]);
					continue;
				}
				int vol = (int)(Calc::Clamp(l.volume * sfxVolume, 0, 1) * 255);
				if (vol != l.vol) { l.vol = vol; snd_stream_volume(streamHnd[1 + i], vol); }
				snd_stream_poll(streamHnd[1 + i]);
			}
			const u64 w3 = NowMicros();
			busyMicros[0] += w1 - w0;
			busyMicros[1] += w2 - w1;
			busyMicros[2] += w3 - w2;
			thd_sleep(10);
		}
		stopMusic();
		for (int i = 0; i < NumLong; i++) stopLong(i);
		return nullptr;
	}

	// long sound handles are negative, short ones positive
	static int playLong(Sample& s, const std::string& name, float volume, bool loop)
	{
		(void)s;
		mutex_lock(&lock);
		int slot = -1;
		for (int i = 0; i < NumLong; i++)
			if (!longs[i].handle) { slot = i; break; }
		int handle = 0;
		if (slot >= 0)
		{
			handle = -(nextHandle++);
			longs[slot].handle = handle;
			longs[slot].started = false;
			longs[slot].done = false;
		}
		mutex_unlock(&lock);
		if (!handle) return 0;
		push({ Cmd::StartLong, name, handle, volume, loop });
		return handle;
	}

	// ---------------------------------------------------------------- interface
	int Play(const char* event, const Vec3* position)
	{
		if (!available) return 0;
		auto it = events.find(event);
		if (it == events.end() || it->second.samples.empty()) return 0;
		const Event& e = it->second;
		const std::string& name = e.samples[rand() % e.samples.size()];
		Sample* s = lookup(name);
		if (s->state == State::Short) return playShort(*s, e.volume, e.loop, position);
		if (s->state == State::Long || s->state == State::Loading || s->state == State::Ready)
			return playLong(*s, name, e.volume, e.loop);
		return 0;
	}

	static std::string voiceName(const char* voice)
	{
		// event:/sfx/ui/dialog/<character>/<line>: the sample is named after the line
		const char* slash = strrchr(voice, '/');
		return slash ? slash + 1 : voice;
	}

	int PlayVoice(const char* voice)
	{
		if (!available) return 0;
		const std::string name = voiceName(voice);
		Sample* s = lookup(name);
		if (s->state == State::Short)
		{
			loadShort(*s, name);
			return playShort(*s, 1.0f, false, nullptr);
		}
		if (s->state == State::Failed || s->state == State::Unknown) return 0;
		return playLong(*s, name, 1.0f, false);   // starts as soon as it is loaded
	}

	void PreloadVoice(const char* voice)
	{
		if (!available) return;
		const std::string name = voiceName(voice);
		Sample* s = lookup(name);
		if (s->state == State::Long)
		{
			s->state = State::Loading;
			push({ Cmd::Load, name, 0, 1, false });
		}
	}

	void Stop(int handle)
	{
		if (handle < 0) { push({ Cmd::StopLong, "", handle, 0, false }); return; }
		if (Voice* v = findVoice(handle))
		{
			if (voiceActive(*v)) snd_sfx_stop(v->chn);
			v->handle = 0;
		}
	}

	bool IsPlaying(int handle)
	{
		if (handle < 0)
		{
			for (const LongSound& l : longs)
				if (l.handle == handle) return !l.done;
			return false;
		}
		Voice* v = findVoice(handle);
		return v && voiceActive(*v);
	}

	void SetPosition(int handle, Vec3 position)
	{
		if (Voice* v = findVoice(handle)) v->position = position;
	}

	void StopAll()
	{
		for (Voice& v : voices)
		{
			if (voiceActive(v)) snd_sfx_stop(v.chn);
			v.handle = 0;
		}
		for (const LongSound& l : longs)
			if (l.handle) push({ Cmd::StopLong, "", l.handle, 0, false });
	}

	void SetListener(Vec3 position, Vec3 forward)
	{
		listenerPos = position;
		listenerForward = forward;
	}

	void Update()
	{
		if (!available) return;
		for (Voice& v : voices)
		{
			if (!v.handle) continue;
			if (!voiceActive(v)) { v.handle = 0; continue; }
			int vol, pan;
			mixFor(v.positional, v.position, v.volume, vol, pan);
			if (vol != v.vol || pan != v.pan)
			{
				v.vol = vol;
				v.pan = pan;
				channelMix(v.chn, vol, pan);
			}
		}
	}

	void PlayMusic(const char* name)
	{
		if (available) push({ Cmd::Music, name ? name : "", 0, 1, false });
	}

	void StopMusic() { PlayMusic(""); }

	void SetMusicVolume(float v)
	{
		musicVolume = v;
		if (available && musicPlaying) snd_stream_volume(streamHnd[0], (int)(Calc::Clamp(v, 0, 1) * 255));
	}

	void SetSfxVolume(float v) { sfxVolume = v; }

	// ---------------------------------------------------------------- start
	static void loadEvents()
	{
		FILE* f = fopen(DATA_ROOT "audio/events.txt", "r");
		if (!f) return;
		char line[512];
		while (fgets(line, sizeof(line), f))
		{
			char* parts[4] = {};
			int n = 0;
			for (char* tok = strtok(line, "|\r\n"); tok && n < 4; tok = strtok(nullptr, "|\r\n"))
				parts[n++] = tok;
			if (n < 4) continue;
			Event e;
			e.loop = atoi(parts[1]) != 0;
			e.volume = (float)atof(parts[2]);
			for (char* s = strtok(parts[3], ","); s; s = strtok(nullptr, ","))
				e.samples.push_back(s);
			events[parts[0]] = e;
		}
		fclose(f);
	}

	bool Init()
	{
		loadEvents();
		if (events.empty())
		{
			snprintf(status, sizeof(status), "no audio data");
			logf_("audio: %saudio/events.txt missing\n", DATA_ROOT);
			return false;
		}
		if (snd_stream_init_ex(2, StreamBuf) < 0)
		{
			snprintf(status, sizeof(status), "stream init failed");
			return false;
		}
		streamHnd[0] = snd_stream_alloc(musicCallback, StreamBuf);
		for (int i = 0; i < NumLong; i++)
		{
			streamHnd[1 + i] = snd_stream_alloc(longCallback, StreamBuf);
			if (streamHnd[1 + i] != SND_STREAM_INVALID) snd_stream_set_userdata(streamHnd[1 + i], &longs[i]);
		}
		ring = (u8*)memalign(32, RingSize);
		if (streamHnd[0] == SND_STREAM_INVALID || !ring)
		{
			snprintf(status, sizeof(status), "no music stream");
			return false;
		}
		int chans = 0;
		for (Voice& v : voices)
			if ((v.chn = snd_sfx_chn_alloc()) >= 0) chans++;
		// every event's short samples into sound RAM now (no disc access while playing)
		int shortCount = 0, longCount = 0;
		for (auto& kv : events)
			for (auto& name : kv.second.samples)
			{
				Sample* s = lookup(name);
				if (s->state == State::Short) { loadShort(*s, name); shortCount += s->state == State::Short; }
				else if (s->state == State::Long) longCount++;
			}
		available = true;
		quit = false;
		thread = thd_create(0, audioThread, nullptr);
		snprintf(status, sizeof(status), "ok, %d events, %d in sound RAM, %d streamed, %d channels", (int)events.size(),
			shortCount, longCount, chans);
		logf_("audio: %s\n", status);
		return true;
	}

	bool Available() { return available; }
	const char* Status() { return status; }
	u64* BusyMicros() { return busyMicros; }

	void Exit()
	{
		if (!available) return;
		quit = true;
		if (thread) thd_join(thread, nullptr);
		snd_sfx_stop_all();
		available = false;
	}
}
