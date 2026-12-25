#ifndef GAME_SERVER_DOUDIZHU_ITEM_PROJECTILE_H
#define GAME_SERVER_DOUDIZHU_ITEM_PROJECTILE_H

#include <engine/shared/protocol.h>
#include <generated/protocol.h>

#include <cstdint>

namespace doudizhu
{
// Impact data of one completed (or evicted) display-only item throw. The
// controller resolves the per-viewer hit position from these coordinates.
struct CItemProjectileImpact
{
	int m_FromSeat = -1;
	int m_FromSpectatorSlot = -1;
	int m_ToSeat = -1;
	int m_ToSpectatorSlot = -1;
};

// One active display-only throwable item (egg or tomato). It does not exist
// as a game world entity: the pool is pure controller state, and Snap emits
// four projected net objects per viewer under a snapshot id guaranteed to be
// disjoint from real players and projected UI slots.
struct CActiveItemProjectile
{
	bool m_Active = false;
	uint32_t m_Serial = 0;
	int m_ItemKind = 0;
	int m_FromSeat = -1;
	int m_FromSpectatorSlot = -1;
	int m_ToSeat = -1;
	int m_ToSpectatorSlot = -1;
	int m_StartTick = 0;
};

class CItemProjectilePool
{
public:
	// Bounded concurrency: a full pool evicts its oldest active projectile and
	// reports its impact immediately instead of growing without bound.
	static constexpr int MAX_ACTIVE = 8;
	static constexpr int FLIGHT_TICKS = 16;

	void Reset();
	void ClearViewer(int ViewerClientId);

	// Adds one projectile into a free slot. If all MAX_ACTIVE slots are busy,
	// evicts the oldest active projectile, writes its impact data to
	// *pEvictedImpact and returns true.
	bool Spawn(int ItemKind, int FromSeat, int FromSpectatorSlot, int ToSeat, int ToSpectatorSlot,
		int StartTick, CItemProjectileImpact *pEvictedImpact = nullptr);

	// Expires active projectiles whose flight reached FLIGHT_TICKS. Writes up
	// to MaxImpacts impacts into pOutImpacts and returns the count.
	int Tick(int NowTick, CItemProjectileImpact *pOutImpacts, int MaxImpacts);

	// Resolves per-viewer snapshot client ids in [0, MAX_CLIENTS) strictly
	// disjoint from pReservedIds[0..MAX_CLIENTS-1]. A projectile keeps its
	// previous id across its flight whenever that id remains unreserved; if a
	// newly joined player takes it, the projectile moves to another free id.
	// Writes -1 for inactive slots or when no free id is available.
	void ResolveViewerSnapIds(int ViewerClientId, const bool *pReservedIds, int *pOutSnapIds);

	const CActiveItemProjectile &Slot(int Index) const { return m_aSlots[Index]; }
	int ActiveCount() const;

private:
	struct CViewerBinding
	{
		uint32_t m_Serial = 0;
		int m_SnapId = -1;
	};
	CActiveItemProjectile m_aSlots[MAX_ACTIVE] = {};
	CViewerBinding m_aViewerBindings[MAX_CLIENTS][MAX_ACTIVE] = {};
	uint32_t m_NextSerial = 1;
};

// Fills a display-only projected CNetObj_Character with neutral idle fields:
// m_Tick = 0 (no client Evolve extrapolation and zero-byte snapshot delta when
// stationary), m_HookX = m_HookY = 0, m_Weapon = -1 (no weapon sprite).
void FillProjectedCharacter(CNetObj_Character &Out, int X, int Y, int Angle,
	int Direction, int Jumped, int Emote);
} // namespace doudizhu

#endif
