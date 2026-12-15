#ifndef GAME_SERVER_DOUDIZHU_ITEM_PROJECTILE_H
#define GAME_SERVER_DOUDIZHU_ITEM_PROJECTILE_H

#include <game/server/entities/pickup.h>

class CGameControllerDouDizhu;

// Display-only throwable item (egg or tomato). It subclasses CPickup so the
// stock rescue scan's ENTTYPE_PICKUP cast remains valid, but Type() returns
// POWERUP_HEALTH (not POWERUP_FREEZE), it never runs pickup logic or collision,
// and Snap draws a projected tee carrying the item skin at the viewer-relative
// trajectory point. No physical projectile, explosion or damage is involved.
class CItemProjectileEntity : public CPickup
{
public:
	static constexpr int FLIGHT_TICKS = 16;
	CItemProjectileEntity(CGameWorld *pGameWorld, CGameControllerDouDizhu *pController, int ItemKind,
		int FromSeat, int FromSpectatorSlot, int ToSeat, int ToSpectatorSlot);

	void Reset() override;
	void Tick() override;
	void TickPaused() override;
	void Snap(int SnappingClient) override;
	bool CanCollide(int ClientId) override { return false; }

private:
	CGameControllerDouDizhu *m_pController;
	int m_ItemKind;
	int m_FromSeat;
	int m_FromSpectatorSlot;
	int m_ToSeat;
	int m_ToSpectatorSlot;
	int m_StartTick;
	bool m_Impacted;
};

#endif
