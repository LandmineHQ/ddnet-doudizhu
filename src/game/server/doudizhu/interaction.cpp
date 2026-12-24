#include "interaction.h"

#include <base/str.h>

#include <generated/protocol.h>

#include <algorithm>

namespace doudizhu
{
bool IsSeatDriven(bool Bot, bool Handoff, bool Delegate)
{
	return Bot || Handoff || Delegate;
}

bool SeatWonSettlement(const CSettleResult &Result, int Seat)
{
	if(!Result.m_Valid || Seat < 0 || Seat >= TABLE_SEATS)
		return false;
	if(Result.m_LandlordSeat < 0 || Result.m_LandlordSeat >= TABLE_SEATS)
		return false;
	const bool IsLandlord = Seat == Result.m_LandlordSeat;
	return IsLandlord == Result.m_LandlordWon;
}

void ResetVictoryTrailEligibility(bool *pEligible, int ClientCount)
{
	if(pEligible == nullptr || ClientCount <= 0)
		return;
	for(int Client = 0; Client < ClientCount; Client++)
		pEligible[Client] = false;
}

void ClearVictoryTrailEligibility(bool *pEligible, int ClientCount, int ClientId)
{
	if(pEligible == nullptr || ClientId < 0 || ClientId >= ClientCount)
		return;
	pEligible[ClientId] = false;
}

bool IsVictoryTrailEligible(const bool *pEligible, int ClientCount, int ClientId)
{
	if(pEligible == nullptr || ClientId < 0 || ClientId >= ClientCount)
		return false;
	return pEligible[ClientId];
}

int FixedViewHiddenWeaponFlags()
{
	return CHARACTERFLAG_WEAPON_HAMMER | CHARACTERFLAG_WEAPON_GUN |
		CHARACTERFLAG_WEAPON_SHOTGUN | CHARACTERFLAG_WEAPON_GRENADE |
		CHARACTERFLAG_WEAPON_LASER | CHARACTERFLAG_WEAPON_NINJA;
}

void ApplyFixedViewWeaponSnapshot(bool WalkableRoom, int *pStockWeapon, int *pStockAmmoCount, int *pDDNetFlags)
{
	if(WalkableRoom)
		return;
	if(pStockWeapon != nullptr)
		*pStockWeapon = -1;
	if(pStockAmmoCount != nullptr)
		*pStockAmmoCount = -1;
	if(pDDNetFlags != nullptr)
		*pDDNetFlags &= ~FixedViewHiddenWeaponFlags();
}

bool CanSpawnControllerCharacter(bool ClientIngame, bool IsSpectatorTeam, bool IsSixup, bool SupportsMaxClients)
{
	return ClientIngame && !IsSpectatorTeam && !IsSixup && SupportsMaxClients;
}

bool IsWalkableCharacterInteraction(bool ClientIngame, bool IsSpectatorTeam, bool FlowWalkable)
{
	return ClientIngame && !IsSpectatorTeam && FlowWalkable;
}

void ReplaceVictoryTrailEligibility(bool *pEligible, int ClientCount, const CSettleResult &Result,
	int SeatCount, const int *pSeatClients, const bool *pSeatBots)
{
	if(pEligible == nullptr || ClientCount <= 0)
		return;
	ResetVictoryTrailEligibility(pEligible, ClientCount);
	if(!Result.m_Valid || pSeatClients == nullptr || SeatCount <= 0)
		return;
	for(int Seat = 0; Seat < SeatCount && Seat < TABLE_SEATS; Seat++)
	{
		const int ClientId = pSeatClients[Seat];
		if(ClientId < 0 || ClientId >= ClientCount)
			continue;
		if(pSeatBots != nullptr && pSeatBots[Seat])
			continue;
		if(!SeatWonSettlement(Result, Seat))
			continue;
		pEligible[ClientId] = true;
	}
}

EBotLevel ResolveBotLevel(int Override, uint32_t RandomBits)
{
	switch(Override)
	{
	case static_cast<int>(EBotLevel::BASIC): return EBotLevel::BASIC;
	case static_cast<int>(EBotLevel::ADVANCED): return EBotLevel::ADVANCED;
	case static_cast<int>(EBotLevel::EXPERT): return EBotLevel::EXPERT;
	default: return static_cast<EBotLevel>(RandomBits % 3);
	}
}

int ItemPrice(EItemKind Item)
{
	switch(Item)
	{
	case EItemKind::EGG: return EGG_PRICE;
	case EItemKind::TOMATO: return TOMATO_PRICE;
	default: return 0;
	}
}

const char *ItemToken(EItemKind Item)
{
	switch(Item)
	{
	case EItemKind::EGG: return "egg";
	case EItemKind::TOMATO: return "tomato";
	default: return "";
	}
}

const char *ItemVoteToken(EItemKind Item)
{
	switch(Item)
	{
	case EItemKind::EGG: return "ddz_item_egg";
	case EItemKind::TOMATO: return "ddz_item_tomato";
	default: return "";
	}
}

const char *ItemSkinName(EItemKind Item)
{
	switch(Item)
	{
	case EItemKind::EGG: return "ddz1_item_egg";
	case EItemKind::TOMATO: return "ddz1_item_tomato";
	default: return "default";
	}
}

const char *ItemEnglishName(EItemKind Item)
{
	switch(Item)
	{
	case EItemKind::EGG: return "egg";
	case EItemKind::TOMATO: return "tomato";
	default: return "item";
	}
}

const char *ItemChineseName(EItemKind Item)
{
	switch(Item)
	{
	case EItemKind::EGG: return "鸡蛋";
	case EItemKind::TOMATO: return "西红柿";
	default: return "道具";
	}
}

bool ParseItemCommand(const char *pCommand, const char *pPrefix, EItemKind *pItem, const char **ppTarget)
{
	if(pCommand == nullptr || pPrefix == nullptr || pItem == nullptr || ppTarget == nullptr)
		return false;
	*ppTarget = nullptr;
	const int PrefixLength = str_length(pPrefix);
	if(PrefixLength <= 0 || str_comp_nocase_num(pCommand, pPrefix, PrefixLength) != 0)
		return false;
	const char *pRest = pCommand + PrefixLength;
	for(int Index = 0; Index < static_cast<int>(EItemKind::COUNT); Index++)
	{
		const EItemKind Item = static_cast<EItemKind>(Index);
		const int Length = str_length(ItemToken(Item));
		if(str_comp_nocase_num(pRest, ItemToken(Item), Length) != 0 || pRest[Length] != ' ')
			continue;
		const char *pTarget = pRest + Length + 1;
		if(pTarget[0] == '\0')
			return false;
		*pItem = Item;
		*ppTarget = pTarget;
		return true;
	}
	return false;
}

CItemTarget ResolveItemTarget(int ViewerSeat, float TargetX, float TargetY,
	const CSpectatorVisual *pSpectators, int SpectatorCount)
{
	constexpr float HIT_RADIUS = 44.0f;
	CItemTarget Result;
	if(ViewerSeat < 0)
	{
		for(int Seat = 0; Seat < TABLE_SEATS; Seat++)
		{
			float X = 0.0f, Y = 0.0f;
			CLayout::SeatOffset(Seat, &X, &Y);
			if(length(vec2(TargetX - X, TargetY - Y)) > HIT_RADIUS)
				continue;
			Result.m_Kind = EItemTargetKind::SEAT;
			Result.m_Seat = Seat;
			return Result;
		}
	}
	for(int Index = 0; Index < SpectatorCount && Index < CVisualId::SPECTATORS_SHOWN; Index++)
	{
		if(pSpectators == nullptr || pSpectators[Index].m_ClientId < 0)
			continue;
		float X = 0.0f, Y = 0.0f;
		CLayout::SpectatorOffset(Index, &X, &Y);
		if(length(vec2(TargetX - X, TargetY - Y)) > HIT_RADIUS)
			continue;
		Result.m_Kind = EItemTargetKind::SPECTATOR;
		Result.m_ClientId = pSpectators[Index].m_ClientId;
		return Result;
	}
	return Result;
}

CItemTarget ResolveSeatedItemTarget(float TargetX, float TargetY,
	const CSpectatorVisual *pSpectators, int SpectatorCount)
{
	constexpr float HIT_RADIUS = 44.0f;
	CItemTarget Result;
	for(int Index = 0; Index < SpectatorCount && Index < CVisualId::SPECTATORS_SHOWN; Index++)
	{
		if(pSpectators == nullptr || pSpectators[Index].m_ClientId < 0)
			continue;
		float X = 0.0f, Y = 0.0f;
		CLayout::SpectatorOffset(Index, &X, &Y);
		if(length(vec2(TargetX - X, TargetY - Y)) > HIT_RADIUS)
			continue;
		Result.m_Kind = EItemTargetKind::SPECTATOR;
		Result.m_ClientId = pSpectators[Index].m_ClientId;
		return Result;
	}
	return Result;
}

bool ResolveItemTrajectory(int ViewerSeat, int SeatCount, int FromSeat, int FromSpectatorSlot,
	int ToSeat, int ToSpectatorSlot, float Elapsed, float Duration, vec2 *pOut)
{
	if(pOut == nullptr || Duration <= 0.0f)
		return false;
	const bool FromSeatOk = FromSeat >= 0 && FromSpectatorSlot < 0;
	const bool FromWatcherOk = FromSpectatorSlot >= 0 && FromSeat < 0;
	const bool ToSeatOk = ToSeat >= 0 && ToSpectatorSlot < 0;
	const bool ToWatcherOk = ToSpectatorSlot >= 0 && ToSeat < 0;
	if((!FromSeatOk && !FromWatcherOk) || (!ToSeatOk && !ToWatcherOk))
		return false;
	if(SeatCount <= 0 || ViewerSeat < -1 || ViewerSeat >= SeatCount)
		return false;
	if(FromSeat >= SeatCount || ToSeat >= SeatCount)
		return false;
	if(FromSpectatorSlot >= CVisualId::SPECTATOR_POSITIONS || ToSpectatorSlot >= CVisualId::SPECTATOR_POSITIONS)
		return false;
	const vec2 From = FromSeatOk ? SeatEffectPosition(ViewerSeat, FromSeat, SeatCount) : SpectatorEffectPosition(FromSpectatorSlot);
	const vec2 To = ToSeatOk ? SeatEffectPosition(ViewerSeat, ToSeat, SeatCount) : SpectatorEffectPosition(ToSpectatorSlot);
	const float T = std::clamp(Elapsed / Duration, 0.0f, 1.0f);
	vec2 Pos(mix(From.x, To.x, T), mix(From.y, To.y, T));
	Pos.y -= 64.0f * std::sin(3.14159265358979323846f * T);
	*pOut = Pos;
	return true;
}

int ResolveItemTargetClientId(int TargetSeat, int TargetClient, int SeatClient,
	bool SeatBot, bool SeatHandoff, bool SeatConnected)
{
	if(TargetSeat >= 0)
	{
		if(SeatBot || SeatHandoff || !SeatConnected)
			return -1;
		return SeatClient;
	}
	return TargetClient;
}

vec2 SeatEffectPosition(int ViewerSeat, int Seat, int SeatCount)
{
	if(SeatCount <= 0 || Seat < 0 || Seat >= SeatCount || ViewerSeat < -1 || ViewerSeat >= SeatCount)
		return vec2(0.0f, 0.0f);
	float X = 0.0f, Y = 0.0f;
	CLayout::SeatOffset(RelativeSeat(Seat, ViewerSeat, SeatCount), &X, &Y);
	return vec2(X, Y - 38.0f);
}

vec2 SpectatorEffectPosition(int SpectatorSlot)
{
	float X = 0.0f, Y = 0.0f;
	CLayout::SpectatorOffset(SpectatorSlot, &X, &Y);
	return vec2(X, Y - 38.0f);
}

int SearchTotalUnits(int Worlds, int Candidates, int Playouts)
{
	if(Worlds <= 0 || Candidates <= 0 || Playouts <= 0)
		return 0;
	return Worlds * Playouts * Candidates;
}

bool NextSearchUnit(CSearchSchedule &Schedule, int Worlds, int Candidates, int Playouts)
{
	if(Worlds <= 0 || Candidates <= 0 || Playouts <= 0 || Schedule.m_Stream >= Worlds * Playouts * Candidates)
		return false;
	const int Stream = Schedule.m_Stream / Candidates;
	Schedule.m_World = Stream / Playouts;
	Schedule.m_Playout = Stream % Playouts;
	Schedule.m_Candidate = Schedule.m_Stream % Candidates;
	Schedule.m_Stream++;
	return true;
}

} // namespace doudizhu
