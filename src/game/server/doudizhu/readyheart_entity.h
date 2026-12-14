#ifndef GAME_SERVER_DOUDIZHU_READYHEART_ENTITY_H
#define GAME_SERVER_DOUDIZHU_READYHEART_ENTITY_H

#include <game/server/entities/pickup.h>

class CGameContext;
class CGameControllerDouDizhu;

// Display-only native health pickup shown beside a ready seat in LOBBY. It
// subclasses CPickup so code that casts ENTTYPE_PICKUP entities to CPickup
// remains valid, but it never runs pickup logic and snaps its position per
// viewer from the controller's viewer-relative layout.
class CReadyHeartEntity : public CPickup
{
public:
	CReadyHeartEntity(CGameWorld *pGameWorld, CGameControllerDouDizhu *pController, int Seat);

	void Reset() override;
	void Tick() override;
	void TickPaused() override;
	void Snap(int SnappingClient) override;
	bool CanCollide(int ClientId) override { return false; }

private:
	CGameControllerDouDizhu *m_pController;
	int m_Seat;
};

#endif
