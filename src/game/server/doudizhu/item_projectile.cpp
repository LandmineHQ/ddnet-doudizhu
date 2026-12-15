#include "item_projectile.h"

#include <game/server/doudizhu/interaction.h>
#include <game/server/doudizhu/presentation.h>
#include <game/server/doudizhu/regions.h>
#include <game/server/gamecontext.h>
#include <game/server/gamemodes/doudizhu.h>

#include <base/str.h>

#include <generated/protocol.h>
#include <game/mapitems.h>

#include <cmath>

CItemProjectileEntity::CItemProjectileEntity(CGameWorld *pGameWorld, CGameControllerDouDizhu *pController, int ItemKind,
	int FromSeat, int FromSpectatorSlot, int ToSeat, int ToSpectatorSlot) :
	CPickup(pGameWorld, POWERUP_HEALTH, 0, LAYER_GAME, 0, PICKUPFLAG_NO_PREDICT),
	m_pController(pController),
	m_ItemKind(ItemKind),
	m_FromSeat(FromSeat),
	m_FromSpectatorSlot(FromSpectatorSlot),
	m_ToSeat(ToSeat),
	m_ToSpectatorSlot(ToSpectatorSlot),
	m_StartTick(0),
	m_Impacted(false)
{
	m_StartTick = GameServer()->Server()->Tick();
}

void CItemProjectileEntity::Reset()
{
	m_MarkedForDestroy = true;
}

void CItemProjectileEntity::Tick()
{
	if(m_pController == nullptr)
	{
		m_MarkedForDestroy = true;
		return;
	}
	if(m_Impacted || GameServer()->Server()->Tick() - m_StartTick < FLIGHT_TICKS)
		return;
	m_Impacted = true;
	m_pController->ItemImpact(m_FromSeat, m_FromSpectatorSlot, m_ToSeat, m_ToSpectatorSlot);
	m_MarkedForDestroy = true;
}

void CItemProjectileEntity::TickPaused()
{
}

void CItemProjectileEntity::Snap(int SnappingClient)
{
	if(m_pController == nullptr || !GetId().has_value())
		return;
	if(SnappingClient < 0)
		return;
	if(GameServer()->GetClientVersion(SnappingClient) < VERSION_DDNET_ENTITY_NETOBJS ||
		!GameServer()->Server()->ClientSupportsServerMaxClients(SnappingClient))
		return;
	const int Elapsed = GameServer()->Server()->Tick() - m_StartTick;
	vec2 Pos;
	if(!m_pController->ItemPositionForViewer(SnappingClient, m_FromSeat, m_FromSpectatorSlot, m_ToSeat, m_ToSpectatorSlot,
		   static_cast<float>(Elapsed), static_cast<float>(FLIGHT_TICKS), &Pos))
		return;
	const int Id = GetId().value();
	const vec2 World = doudizhu::TABLE_ORIGIN + Pos;

	CNetObj_ClientInfo ClientInfo = {};
	CNetObj_PlayerInfo PlayerInfo = {};
	PlayerInfo.m_ClientId = Id;
	PlayerInfo.m_Team = TEAM_BLUE;
	PlayerInfo.m_Latency = 0;
	CNetObj_Character Character = {};
	Character.m_Tick = GameServer()->Server()->Tick();
	Character.m_X = round_to_int(World.x);
	Character.m_Y = round_to_int(World.y);
	Character.m_VelX = 0;
	Character.m_VelY = 0;
	Character.m_Angle = 0;
	Character.m_Direction = 0;
	Character.m_Jumped = 0;
	Character.m_HookedPlayer = -1;
	Character.m_HookState = 0;
	Character.m_HookTick = 0;
	Character.m_HookX = round_to_int(World.x);
	Character.m_HookY = round_to_int(World.y);
	Character.m_HookDx = 0;
	Character.m_HookDy = 0;
	Character.m_PlayerFlags = 0;
	Character.m_Health = 10;
	Character.m_Armor = 0;
	Character.m_AmmoCount = -1;
	Character.m_Weapon = -1;
	Character.m_Emote = EMOTE_NORMAL;
	Character.m_AttackTick = 0;
	CNetObj_DDNetCharacter DDNetCharacter = {};
	DDNetCharacter.m_Flags = doudizhu::ProjectedCharacterFlags();
	DDNetCharacter.m_FreezeEnd = 0;
	DDNetCharacter.m_Jumps = 2;
	DDNetCharacter.m_TeleCheckpoint = -1;
	DDNetCharacter.m_StrongWeakId = Id;
	DDNetCharacter.m_JumpedTotal = 0;
	DDNetCharacter.m_NinjaActivationTick = -1;
	DDNetCharacter.m_FreezeStart = 0;
	DDNetCharacter.m_TargetX = 0;
	DDNetCharacter.m_TargetY = 100;
	DDNetCharacter.m_TuneZoneOverride = TuneZone::OVERRIDE_NONE;

	StrToInts(ClientInfo.m_aName, std::size(ClientInfo.m_aName), "");
	StrToInts(ClientInfo.m_aClan, std::size(ClientInfo.m_aClan), "");
	ClientInfo.m_Country = -1;
	StrToInts(ClientInfo.m_aSkin, std::size(ClientInfo.m_aSkin),
		doudizhu::ItemSkinName(static_cast<doudizhu::EItemKind>(m_ItemKind)));
	ClientInfo.m_UseCustomColor = 0;
	ClientInfo.m_ColorBody = 0;
	ClientInfo.m_ColorFeet = 0;

	GameServer()->Server()->SnapNewItem(Id, ClientInfo);
	GameServer()->Server()->SnapNewItem(Id, PlayerInfo);
	GameServer()->Server()->SnapNewItem(Id, Character);
	GameServer()->Server()->SnapNewItem(Id, DDNetCharacter);
}
