#include "readyheart_entity.h"

#include <game/mapitems.h>
#include <game/server/gamecontext.h>
#include <game/server/gamemodes/doudizhu.h>

#include <generated/protocol.h>

CReadyHeartEntity::CReadyHeartEntity(CGameWorld *pGameWorld, CGameControllerDouDizhu *pController, int Seat) :
	CPickup(pGameWorld, POWERUP_HEALTH, 0, LAYER_GAME, 0, PICKUPFLAG_NO_PREDICT),
	m_pController(pController),
	m_Seat(Seat)
{
}

void CReadyHeartEntity::Reset()
{
	m_MarkedForDestroy = true;
}

void CReadyHeartEntity::Tick()
{
}

void CReadyHeartEntity::TickPaused()
{
}

void CReadyHeartEntity::Snap(int SnappingClient)
{
	if(m_pController == nullptr || !GetId().has_value())
		return;
	vec2 Pos;
	if(!m_pController->ReadyHeartPositionForViewer(SnappingClient, m_Seat, &Pos))
		return;
	if(NetworkClipped(SnappingClient, Pos))
		return;
	m_Pos = Pos;
	const int ClientVersion = GameServer()->GetClientVersion(SnappingClient);
	const bool Sixup = Server()->IsSixup(SnappingClient);
	GameServer()->SnapPickup(CSnapContext(ClientVersion, Sixup, SnappingClient), *GetId(), Pos, POWERUP_HEALTH, 0, 0,
		PICKUPFLAG_NO_PREDICT);
}
