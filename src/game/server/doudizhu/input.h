#ifndef GAME_SERVER_DOUDIZHU_INPUT_H
#define GAME_SERVER_DOUDIZHU_INPUT_H

#include <game/gamecore.h>

// Fire is a wrapping counter, not a boolean. Clearing the remembered counter
// while a view changes therefore turns whatever the client is still holding into
// a fresh press edge, which is how a settlement could join a table the player
// never asked to join. The gate drops that edge until one released input has
// been seen; after that, normal counter edge detection applies again.
//
// Reopening has to re-base the comparison, not just unlock it: the counter keeps
// advancing while the gate is closed, and comparing the first packet after the
// change against the value from before it would replay every press the client
// made in between as one burst.
//
// Chat, menu and scoreboard focus use the same gate: while any UI has focus the
// controller keeps the gate armed and does not feed the raw UI packets to
// Observe(), so closing the chat with Enter (or clicking inside it) cannot leak
// a synthetic press into the table button under the cursor. The first gameplay
// packet after UI exit only re-bases the counter (when already released) or
// waits for a release, so normal clicks work again immediately afterwards.
class CInputClickGate
{
	bool m_RequireRelease = false;
	// Counter value of the packet that reopened the gate, or -1 while the gate
	// is open and already re-based. Comparing the next packet against this value
	// makes the reopening itself a non press and the following edge a real one.
	int m_ReopenFire = -1;

public:
	void RequireRelease()
	{
		m_RequireRelease = true;
		m_ReopenFire = -1;
	}
	void Reset()
	{
		m_RequireRelease = false;
		m_ReopenFire = -1;
	}

	// Records a packet without acting on it. Only a released button reopens the
	// gate; while it stays held the packet is dropped, whatever the counter did.
	void Observe(const CNetObj_PlayerInput &Input)
	{
		if(m_RequireRelease && (Input.m_Fire & 1) == 0)
		{
			m_RequireRelease = false;
			m_ReopenFire = Input.m_Fire;
		}
	}

	bool Pressed(const CNetObj_PlayerInput &Previous, const CNetObj_PlayerInput &Current)
	{
		if(m_RequireRelease)
		{
			// This packet is still part of the interrupted gesture: it may end
			// the gesture, but it never applies an action.
			Observe(Current);
			return false;
		}
		int PrevFire = Previous.m_Fire;
		if(m_ReopenFire >= 0)
		{
			PrevFire = m_ReopenFire;
			m_ReopenFire = -1;
		}
		return CountInput(PrevFire, Current.m_Fire).m_Presses > 0;
	}
};

// Same idea for keys that are booleans instead of counters: a key that is still
// held across a view change does not count as a new press.
class CInputHoldGate
{
	bool m_RequireRelease = false;

public:
	void RequireRelease() { m_RequireRelease = true; }
	void Reset() { m_RequireRelease = false; }

	void Observe(const CNetObj_PlayerInput &Input)
	{
		if((Input.m_Jump & 1) == 0)
			m_RequireRelease = false;
	}

	bool Pressed(const CNetObj_PlayerInput &Previous, const CNetObj_PlayerInput &Current)
	{
		if(m_RequireRelease)
		{
			if((Current.m_Jump & 1) == 0)
				m_RequireRelease = false;
			return false;
		}
		// m_Jump is a boolean, so this is a rising edge and not a counter press.
		// Counting it as a wrapping counter would read a release (1 -> 0) as one
		// press, because the counter runs from 1 round to 0 and back to 1.
		return (Previous.m_Jump & 1) == 0 && (Current.m_Jump & 1) != 0;
	}
};

// Input of the two walkable rooms: the resource room and the lobby. Movement,
// jump, colliding, hook, hammer and gun stay in the packet, because the rooms
// are places a player walks and plays in. The projected tees carry
// CHARACTERFLAG_COLLISION_DISABLED and the hit-disabled flags, so the local tee
// can walk, jump and hook around them without colliding with UI objects.
//
// The cursor (m_TargetX, m_TargetY), the player flags and the fire/weapon fields
// are kept: the buttons are hit tested in viewer relative space, the flags still
// carry chat, menu and scoreboard focus, and the character fires its weapon.
// CRoomFireFilter is what keeps a UI button click from also swinging the hammer
// or firing the gun.
inline void NeutralizeRoomInput(CNetObj_PlayerInput *pInput)
{
	(void)pInput;
}

// Input of the table and of the spectator view. Both are fixed compositions:
// the local tee is the anchor every projected offset is measured from, so it
// must not move, jump or act at all. Only the cursor and the player flags
// survive: the flags carry chat, menu and scoreboard focus, and clearing them
// would change how the client is allowed to type while it sits at the table.
inline void NeutralizeFixedViewInput(CNetObj_PlayerInput *pInput)
{
	pInput->m_Direction = 0;
	pInput->m_Jump = 0;
	pInput->m_Fire = 0;
	pInput->m_Hook = 0;
	pInput->m_WantedWeapon = 0;
	pInput->m_NextWeapon = 0;
	pInput->m_PrevWeapon = 0;
}

// Remembers the fire counter seen by the room input path so a UI button click
// never turns into a hammer or gun shot on press or release.
//
// The stock character only fires on a rising press edge (CountInput on m_Fire),
// so dropping a click by zeroing m_Fire for one frame would make the releasing
// packet look like a fresh press edge. This filter builds an independent counter
// that only advances on real world clicks and closes any held odd state when a
// click was consumed by the UI.
class CRoomFireFilter
{
	int m_OutFire = 0;

public:
	void Reset() { m_OutFire = 0; }
	// Re-bases the output on a counter that was already fed to the character.
	// A held odd counter is closed forward by one step (a release, never a
	// press); an even counter is kept unchanged. Clearing the counter instead
	// would make CountInput wrap through odd values and fire the hammer.
	void ContinueFrom(int Fire)
	{
		m_OutFire = Fire & INPUT_STATE_MASK;
		CloseHeld();
	}
	// Ends a held odd state with a single forward release step without creating
	// a press edge, and without resetting an even counter to zero.
	void CloseHeld()
	{
		if((m_OutFire & 1) != 0)
			m_OutFire = (m_OutFire + 1) & INPUT_STATE_MASK;
	}
	int Value() const { return m_OutFire; }

	// Advances only on a gameplay press already confirmed by the click gate.
	// FireDown is the raw low bit of the packet: a held press produces an odd
	// output, a press released inside one packet advances by two.
	void UpdatePress(bool Pressed, bool FireDown)
	{
		if(Pressed)
		{
			CloseHeld();
			m_OutFire = (m_OutFire + (FireDown ? 1 : 2)) & INPUT_STATE_MASK;
			return;
		}
		if(!FireDown)
			CloseHeld();
	}

	void Update(const CNetObj_PlayerInput &Previous, const CNetObj_PlayerInput &Current, bool ConsumedByUi)
	{
		const int Presses = CountInput(Previous.m_Fire, Current.m_Fire).m_Presses;
		if(ConsumedByUi)
		{
			// The click belonged to a UI button: never fire and never leave an odd
			// held state that the release packet could turn into an edge.
			CloseHeld();
			return;
		}
		if(Presses > 0)
		{
			CloseHeld();
			m_OutFire = (m_OutFire + ((Current.m_Fire & 1) != 0 ? 1 : 2)) & INPUT_STATE_MASK;
			return;
		}
		if((Current.m_Fire & 1) == 0)
			CloseHeld();
	}
};

#endif // GAME_SERVER_DOUDIZHU_INPUT_H
