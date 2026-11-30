// Title screen (Titlescreen.cs) and the postcard map (Overworld.cs).
#pragma once
#include "math3d.h"

namespace Title
{
	enum Result { None, ToOverworld, Exit };
	void Enter();
	Result Update(float dt);
	void Render();              // 3D + 2D
}

namespace Overworld
{
	enum Result { None, ToTitle, EnterLevel };
	void Enter(bool startOnLastSelected);
	Result Update(float dt);
	bool RestartRequested();    // "Restart" was chosen on the entry (erase the record)
	void Render();
}

// shared parts
namespace UI
{
	void Overlay(double elapsed);          // moving overlay layer (additive) + vignette
	void Prompts(const char* confirm, const char* cancel);
	void Version();
}
