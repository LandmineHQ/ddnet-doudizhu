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

const char *ItemPriceLabel(EItemKind Item, ELanguage Language)
{
	(void)Item;
	(void)Language;
	return "";
}

bool ShouldEmitDelegateEffect(bool Delegated, bool Bot, bool Handoff, int SeatClientId, int LastEmitTick, int NowTick)
{
	if(!Delegated || Bot || Handoff || SeatClientId < 0)
		return false;
	if(LastEmitTick < 0)
		return true;
	return NowTick - LastEmitTick >= DELEGATE_EFFECT_INTERVAL_TICKS;
}

CItemTarget ResolveItemTarget(int ViewerSeat, int SeatCount, int ViewerClientId, float TargetX, float TargetY,
	const bool *pSeatOccupied, const CSpectatorVisual *pSpectators, int SpectatorCount)
{
	constexpr float HIT_RADIUS = CLayout::ITEM_TARGET_HIT_RADIUS;
	CItemTarget Result;
	if(SeatCount > 0 && SeatCount <= TABLE_SEATS)
	{
		if(ViewerSeat >= 0)
		{
			for(int Relative = 1; Relative < SeatCount; Relative++)
			{
				const int Seat = (ViewerSeat + Relative) % SeatCount;
				if(pSeatOccupied != nullptr && !pSeatOccupied[Seat])
					continue;
				float X = 0.0f, Y = 0.0f;
				CLayout::SeatOffset(Relative, &X, &Y);
				if(length(vec2(TargetX - X, TargetY - Y)) > HIT_RADIUS)
					continue;
				Result.m_Kind = EItemTargetKind::SEAT;
				Result.m_Seat = Seat;
				return Result;
			}
		}
		else
		{
			for(int Seat = 0; Seat < SeatCount; Seat++)
			{
				if(pSeatOccupied != nullptr && !pSeatOccupied[Seat])
					continue;
				float X = 0.0f, Y = 0.0f;
				CLayout::SeatOffset(Seat, &X, &Y);
				if(length(vec2(TargetX - X, TargetY - Y)) > HIT_RADIUS)
					continue;
				Result.m_Kind = EItemTargetKind::SEAT;
				Result.m_Seat = Seat;
				return Result;
			}
		}
	}
	const int Listed = std::min(std::max(0, SpectatorCount), CVisualId::SPECTATORS_SHOWN);
	for(int Index = 0; Index < Listed; Index++)
	{
		if(pSpectators == nullptr || pSpectators[Index].m_ClientId < 0 || pSpectators[Index].m_ClientId == ViewerClientId)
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

void CItemWheelState::Clear()
{
	*this = CItemWheelState{};
}

CItemWheelTargetInfo ResolveActiveItemWheelTarget(const CItemWheelState &Wheel, int ViewerSeat, int SeatCount,
	int ViewerClientId, const bool *pSeatOccupied, const int *pSeatClients, const bool *pSeatBots,
	const bool *pSeatHandoffs, const CVisualIdentity *pSeatIdentities, const CSpectatorVisual *pSpectators,
	int SpectatorCount)
{
	CItemWheelTargetInfo Info;
	if(!Wheel.m_Active)
		return Info;
	if(Wheel.m_TargetKind == EItemTargetKind::SEAT)
	{
		const int Seat = Wheel.m_TargetSeat;
		if(Seat < 0 || Seat >= SeatCount || Seat >= TABLE_SEATS)
			return Info;
		if(ViewerSeat >= 0 && Seat == ViewerSeat)
			return Info;
		if(pSeatOccupied != nullptr && !pSeatOccupied[Seat])
			return Info;
		if(pSeatClients != nullptr && pSeatClients[Seat] != Wheel.m_TargetSeatClient)
			return Info;
		if(pSeatBots != nullptr && pSeatBots[Seat] != Wheel.m_TargetSeatBot)
			return Info;
		if(pSeatHandoffs != nullptr && pSeatHandoffs[Seat] != Wheel.m_TargetSeatHandoff)
			return Info;
		if(pSeatIdentities == nullptr || str_comp(pSeatIdentities[Seat].m_aName, Wheel.m_aTargetName) != 0)
			return Info;
		const int Relative = RelativeSeat(Seat, ViewerSeat, SeatCount);
		CLayout::SeatOffset(Relative, &Info.m_TargetX, &Info.m_TargetY);
		Info.m_Valid = true;
		Info.m_IsSpectator = false;
		Info.m_Seat = Seat;
		return Info;
	}
	if(Wheel.m_TargetKind == EItemTargetKind::SPECTATOR)
	{
		const int TargetClient = Wheel.m_TargetClientId;
		if(TargetClient < 0 || TargetClient == ViewerClientId)
			return Info;
		const int Listed = std::min(std::max(0, SpectatorCount), CVisualId::SPECTATORS_SHOWN);
		for(int Slot = 0; Slot < Listed; Slot++)
		{
			if(pSpectators == nullptr || pSpectators[Slot].m_ClientId != TargetClient)
				continue;
			if(str_comp(pSpectators[Slot].m_Identity.m_aName, Wheel.m_aTargetName) != 0)
				return Info;
			CLayout::SpectatorOffset(Slot, &Info.m_TargetX, &Info.m_TargetY);
			Info.m_Valid = true;
			Info.m_IsSpectator = true;
			Info.m_SpectatorSlot = Slot;
			return Info;
		}
	}
	return Info;
}

void StepItemWheelHover(CItemWheelState &Wheel, int NowTick, bool Allowed, int ViewerSeat, int SeatCount,
	int ViewerClientId, float CursorX, float CursorY, const bool *pSeatOccupied, const int *pSeatClients,
	const bool *pSeatBots, const bool *pSeatHandoffs, const CVisualIdentity *pSeatIdentities,
	const CSpectatorVisual *pSpectators, int SpectatorCount)
{
	if(!Allowed)
	{
		Wheel.Clear();
		return;
	}
	CItemWheelTargetInfo Info;
	if(Wheel.m_Active)
	{
		Info = ResolveActiveItemWheelTarget(Wheel, ViewerSeat, SeatCount, ViewerClientId, pSeatOccupied, pSeatClients,
			pSeatBots, pSeatHandoffs, pSeatIdentities, pSpectators, SpectatorCount);
		if(!Info.m_Valid)
			Wheel.Clear();
	}
	if(Wheel.m_Active &&
		HitTestItemWheelOption(Info.m_IsSpectator, Info.m_TargetX, Info.m_TargetY, CursorX, CursorY) >= 0)
	{
		Wheel.m_LastHoverTick = NowTick;
		return;
	}
	const CItemTarget Hovered = ResolveItemTarget(ViewerSeat, SeatCount, ViewerClientId, CursorX, CursorY, pSeatOccupied,
		pSpectators, SpectatorCount);
	if(Hovered.m_Kind != EItemTargetKind::NONE)
	{
		if(Wheel.m_Active && Wheel.m_TargetKind == Hovered.m_Kind &&
			(Hovered.m_Kind == EItemTargetKind::SEAT ? Wheel.m_TargetSeat == Hovered.m_Seat :
								     Wheel.m_TargetClientId == Hovered.m_ClientId))
		{
			Wheel.m_LastHoverTick = NowTick;
			return;
		}
		CItemWheelState Next;
		Next.m_Active = true;
		Next.m_TargetKind = Hovered.m_Kind;
		if(Hovered.m_Kind == EItemTargetKind::SEAT)
		{
			const int Seat = Hovered.m_Seat;
			Next.m_TargetSeat = Seat;
			if(pSeatClients != nullptr)
				Next.m_TargetSeatClient = pSeatClients[Seat];
			if(pSeatBots != nullptr)
				Next.m_TargetSeatBot = pSeatBots[Seat];
			if(pSeatHandoffs != nullptr)
				Next.m_TargetSeatHandoff = pSeatHandoffs[Seat];
			if(pSeatIdentities != nullptr)
				str_copy(Next.m_aTargetName, pSeatIdentities[Seat].m_aName, sizeof(Next.m_aTargetName));
		}
		else
		{
			Next.m_TargetClientId = Hovered.m_ClientId;
			const int Listed = std::min(std::max(0, SpectatorCount), CVisualId::SPECTATORS_SHOWN);
			for(int Slot = 0; Slot < Listed; Slot++)
			{
				if(pSpectators != nullptr && pSpectators[Slot].m_ClientId == Hovered.m_ClientId)
				{
					str_copy(Next.m_aTargetName, pSpectators[Slot].m_Identity.m_aName, sizeof(Next.m_aTargetName));
					break;
				}
			}
		}
		Next.m_LastHoverTick = NowTick;
		Wheel = Next;
		return;
	}
	if(Wheel.m_Active && NowTick - Wheel.m_LastHoverTick >= ITEM_WHEEL_LEAVE_TICKS)
		Wheel.Clear();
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
