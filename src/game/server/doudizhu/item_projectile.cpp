#include "item_projectile.h"

namespace doudizhu
{
namespace
{
constexpr int INVALID_ID = -1;
}

void CItemProjectilePool::Reset()
{
	for(CActiveItemProjectile &Slot : m_aSlots)
		Slot = CActiveItemProjectile{};
	for(auto &aBindings : m_aViewerBindings)
	{
		for(CViewerBinding &Binding : aBindings)
			Binding = CViewerBinding{};
	}
	m_NextSerial = 1;
}

void CItemProjectilePool::ClearViewer(int ViewerClientId)
{
	if(ViewerClientId < 0 || ViewerClientId >= MAX_CLIENTS)
		return;
	for(CViewerBinding &Binding : m_aViewerBindings[ViewerClientId])
		Binding = CViewerBinding{};
}

bool CItemProjectilePool::Spawn(int ItemKind, int FromSeat, int FromSpectatorSlot, int ToSeat, int ToSpectatorSlot,
	int StartTick, CItemProjectileImpact *pEvictedImpact)
{
	int Chosen = -1;
	for(int Index = 0; Index < MAX_ACTIVE; Index++)
	{
		if(!m_aSlots[Index].m_Active)
		{
			Chosen = Index;
			break;
		}
	}

	bool Evicted = false;
	if(Chosen < 0)
	{
		Chosen = 0;
		for(int Index = 1; Index < MAX_ACTIVE; Index++)
		{
			if(m_aSlots[Index].m_StartTick < m_aSlots[Chosen].m_StartTick ||
				(m_aSlots[Index].m_StartTick == m_aSlots[Chosen].m_StartTick &&
					m_aSlots[Index].m_Serial < m_aSlots[Chosen].m_Serial))
				Chosen = Index;
		}
		if(pEvictedImpact != nullptr)
		{
			pEvictedImpact->m_FromSeat = m_aSlots[Chosen].m_FromSeat;
			pEvictedImpact->m_FromSpectatorSlot = m_aSlots[Chosen].m_FromSpectatorSlot;
			pEvictedImpact->m_ToSeat = m_aSlots[Chosen].m_ToSeat;
			pEvictedImpact->m_ToSpectatorSlot = m_aSlots[Chosen].m_ToSpectatorSlot;
		}
		Evicted = true;
	}

	CActiveItemProjectile &Slot = m_aSlots[Chosen];
	Slot.m_Active = true;
	Slot.m_Serial = m_NextSerial++;
	if(m_NextSerial == 0)
		m_NextSerial = 1;
	Slot.m_ItemKind = ItemKind;
	Slot.m_FromSeat = FromSeat;
	Slot.m_FromSpectatorSlot = FromSpectatorSlot;
	Slot.m_ToSeat = ToSeat;
	Slot.m_ToSpectatorSlot = ToSpectatorSlot;
	Slot.m_StartTick = StartTick;
	return Evicted;
}

int CItemProjectilePool::Tick(int NowTick, CItemProjectileImpact *pOutImpacts, int MaxImpacts)
{
	int Count = 0;
	for(int Index = 0; Index < MAX_ACTIVE; Index++)
	{
		CActiveItemProjectile &Slot = m_aSlots[Index];
		if(!Slot.m_Active || NowTick - Slot.m_StartTick < FLIGHT_TICKS)
			continue;
		if(pOutImpacts != nullptr && Count < MaxImpacts)
		{
			pOutImpacts[Count].m_FromSeat = Slot.m_FromSeat;
			pOutImpacts[Count].m_FromSpectatorSlot = Slot.m_FromSpectatorSlot;
			pOutImpacts[Count].m_ToSeat = Slot.m_ToSeat;
			pOutImpacts[Count].m_ToSpectatorSlot = Slot.m_ToSpectatorSlot;
			Count++;
		}
		Slot = CActiveItemProjectile{};
	}
	return Count;
}

void CItemProjectilePool::ResolveViewerSnapIds(int ViewerClientId, const bool *pReservedIds, int *pOutSnapIds)
{
	if(pOutSnapIds == nullptr)
		return;
	for(int Index = 0; Index < MAX_ACTIVE; Index++)
		pOutSnapIds[Index] = INVALID_ID;
	if(ViewerClientId < 0 || ViewerClientId >= MAX_CLIENTS || pReservedIds == nullptr)
		return;

	bool aClaimed[MAX_CLIENTS] = {};
	int aAvoidId[MAX_ACTIVE];
	for(int &Avoid : aAvoidId)
		Avoid = INVALID_ID;

	// Pass 1: preserve bound ids for still-active projectiles whose id is still
	// unreserved and unclaimed. A replacement projectile in the same slot
	// remembers the old id for this tick so it does not appear to teleport as a
	// continuous streak from the evicted projectile's landing point.
	for(int SlotIndex = 0; SlotIndex < MAX_ACTIVE; SlotIndex++)
	{
		CViewerBinding &Binding = m_aViewerBindings[ViewerClientId][SlotIndex];
		const CActiveItemProjectile &Slot = m_aSlots[SlotIndex];
		if(!Slot.m_Active)
		{
			Binding = CViewerBinding{};
			continue;
		}
		if(Binding.m_Serial == Slot.m_Serial)
		{
			if(Binding.m_SnapId >= 0 && Binding.m_SnapId < MAX_CLIENTS &&
				!pReservedIds[Binding.m_SnapId] && !aClaimed[Binding.m_SnapId])
			{
				pOutSnapIds[SlotIndex] = Binding.m_SnapId;
				aClaimed[Binding.m_SnapId] = true;
			}
			else
				Binding = CViewerBinding{};
		}
		else
		{
			aAvoidId[SlotIndex] = Binding.m_SnapId;
			Binding = CViewerBinding{};
		}
	}

	// Pass 2: assign from the top of the free gap downward. Staying away from
	// low ids keeps newly joining players (who occupy the lowest free ids)
	// from immediately colliding with a projectile in flight.
	for(int SlotIndex = 0; SlotIndex < MAX_ACTIVE; SlotIndex++)
	{
		const CActiveItemProjectile &Slot = m_aSlots[SlotIndex];
		if(!Slot.m_Active || pOutSnapIds[SlotIndex] >= 0)
			continue;

		int Chosen = INVALID_ID;
		int Fallback = INVALID_ID;
		for(int Id = MAX_CLIENTS - 1; Id >= 0; Id--)
		{
			if(pReservedIds[Id] || aClaimed[Id])
				continue;
			if(Id != aAvoidId[SlotIndex])
			{
				Chosen = Id;
				break;
			}
			Fallback = Id;
		}
		if(Chosen < 0)
			Chosen = Fallback;
		if(Chosen < 0)
			continue;

		m_aViewerBindings[ViewerClientId][SlotIndex].m_Serial = Slot.m_Serial;
		m_aViewerBindings[ViewerClientId][SlotIndex].m_SnapId = Chosen;
		pOutSnapIds[SlotIndex] = Chosen;
		aClaimed[Chosen] = true;
	}
}

int CItemProjectilePool::ActiveCount() const
{
	int Count = 0;
	for(const CActiveItemProjectile &Slot : m_aSlots)
	{
		if(Slot.m_Active)
			Count++;
	}
	return Count;
}

void FillProjectedCharacter(CNetObj_Character &Out, int X, int Y, int Angle,
	int Direction, int Jumped, int Emote)
{
	Out = CNetObj_Character{};
	Out.m_Tick = 0;
	Out.m_X = X;
	Out.m_Y = Y;
	Out.m_VelX = 0;
	Out.m_VelY = 0;
	Out.m_Angle = Angle;
	Out.m_Direction = Direction;
	Out.m_Jumped = Jumped;
	Out.m_HookedPlayer = -1;
	Out.m_HookState = 0;
	Out.m_HookTick = 0;
	Out.m_HookX = 0;
	Out.m_HookY = 0;
	Out.m_HookDx = 0;
	Out.m_HookDy = 0;
	Out.m_PlayerFlags = 0;
	Out.m_Health = 10;
	Out.m_Armor = 0;
	Out.m_AmmoCount = -1;
	Out.m_Weapon = -1;
	Out.m_Emote = Emote;
	Out.m_AttackTick = 0;
}
} // namespace doudizhu
