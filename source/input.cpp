#include "input.h"
#include <kos.h>
#include <dc/maple.h>
#include <dc/maple/controller.h>

namespace Controls
{
	Vec2 Move, Camera;
	VirtualAction Jump{ .1f }, Dash{ .1f }, Climb{ 0 }, Confirm{ 0 }, Cancel{ 0 };

	enum : u32
	{
		BtnJump = CONT_A | CONT_Y,
		BtnDash = CONT_X | CONT_B,
		BtnConfirm = CONT_A,
		BtnCancel = CONT_B,
		// virtual: analog triggers and the stick for menus
		BtnClimb = 1u << 30,
		BtnStickUp = 1u << 26, BtnStickDown = 1u << 27, BtnStickLeft = 1u << 28, BtnStickRight = 1u << 29,
	};

	static u32 held, prev, pressed;
	static int rawX, rawY, rawL, rawR;
	static bool rawConnected;

	static void sampleAction(VirtualAction& a, u32 mask)
	{
		a.down = (held & mask) != 0;
		if (pressed & mask)
			a.tPressed = a.buffer > 0 ? a.buffer : 1.0f / 60.0f;
	}

#ifdef AUTOPLAY
	u32 AutoButtons;
#endif

	void Sample()
	{
		prev = held;
		held = 0;
		Vec2 stick;
		maple_device_t* dev = maple_enum_type(0, MAPLE_FUNC_CONTROLLER);
		if (dev)
		{
			cont_state_t* st = (cont_state_t*)maple_dev_status(dev);
			rawConnected = st != nullptr;
			if (st)
			{
				rawX = st->joyx; rawY = st->joyy; rawL = st->ltrig; rawR = st->rtrig;
				held = st->buttons;
				if (st->ltrig > 64 || st->rtrig > 64) held |= BtnClimb;
				stick = Vec2(st->joyx / 127.0f, st->joyy / 127.0f);   // positive joyy = down, like Foster
				if (stick.y < -0.5f) held |= BtnStickUp;
				if (stick.y > 0.5f) held |= BtnStickDown;
				if (stick.x < -0.5f) held |= BtnStickLeft;
				if (stick.x > 0.5f) held |= BtnStickRight;
			}
		}
#ifdef AUTOPLAY
		held |= AutoButtons;
#endif
		pressed = held & ~prev;

		sampleAction(Jump, BtnJump);
		sampleAction(Dash, BtnDash);
		sampleAction(Climb, BtnClimb);
		sampleAction(Confirm, BtnConfirm);
		sampleAction(Cancel, BtnCancel);

		float len = stick.Length();
		if (len > 1) stick = stick / len;
		Move = len < 0.35f ? Vec2() : stick;

		Camera = Vec2();
		if (held & CONT_DPAD_LEFT) Camera.x -= 1;
		if (held & CONT_DPAD_RIGHT) Camera.x += 1;
		if (held & CONT_DPAD_UP) Camera.y -= 1;
		if (held & CONT_DPAD_DOWN) Camera.y += 1;
	}

	bool StartPressed() { return pressed & CONT_START; }
	bool MenuUp() { return pressed & (CONT_DPAD_UP | BtnStickUp); }
	bool MenuDown() { return pressed & (CONT_DPAD_DOWN | BtnStickDown); }
	bool MenuLeft() { return pressed & (CONT_DPAD_LEFT | BtnStickLeft); }
	bool MenuRight() { return pressed & (CONT_DPAD_RIGHT | BtnStickRight); }

	void RawState(u32& buttons, int& joyx, int& joyy, int& ltrig, int& rtrig, bool& connected)
	{
		buttons = held; joyx = rawX; joyy = rawY; ltrig = rawL; rtrig = rawR; connected = rawConnected;
	}

	void Step(float delta)
	{
		VirtualAction* all[] = { &Jump, &Dash, &Climb, &Confirm, &Cancel };
		for (auto* a : all)
			if (a->tPressed > 0)
				a->tPressed -= delta;
	}
}
