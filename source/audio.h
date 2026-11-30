// Audio (equivalent to the FMOD-based Source/Audio): streamed music and positional sound effects.
// The files come from tools/audio.py: romfs:/audio/{music,sfx}/*.ogg and romfs:/audio/events.txt.
#pragma once
#include "platform.h"
#include "math3d.h"

namespace Audio
{
	bool Init();                 // false if the DSP failed to start (missing sdmc:/3ds/dspfirm.cdc)
	void Exit();
	bool Available();

	// sound effects: returns a handle (0 = did not play). position != nullptr => 3D sound
	int Play(const char* event, const Vec3* position = nullptr);
	inline int Play(const char* event, Vec3 position) { return Play(event, &position); }
	// dialog voice line ("granny/granny1_01_g1")
	int PlayVoice(const char* voice);
	// starts decoding a voice line ahead of time (when a dialog begins)
	void PreloadVoice(const char* voice);
	void Stop(int handle);
	bool IsPlaying(int handle);
	void SetPosition(int handle, Vec3 position);
	void StopAll();

	// the camera (Audio.SetListener(Camera))
	void SetListener(Vec3 position, Vec3 forward);
	// recomputes volume and panning of 3D sounds; once per frame
	void Update();

	void PlayMusic(const char* name);     // "mus_lvl1"...
	void StopMusic();
	void SetMusicVolume(float v);
	void SetSfxVolume(float v);

	const char* Status();                // text for the bottom screen
	u64* BusyMicros();                   // audio thread work time: requests, music, long sounds
}
