#ifndef GAME_SERVER_DOUDIZHU_INTERACTION_H
#define GAME_SERVER_DOUDIZHU_INTERACTION_H

#include "bot.h"
#include "presentation.h"

#include <base/vmath.h>

namespace doudizhu
{
// Pure controller helpers. They keep seat control, AI naming and target
// geometry outside the already large controller without moving game state here.
bool IsSeatDriven(bool Bot, bool Handoff, bool Delegate);

// True when Seat is on the winning side of a valid settled hand. A landlord win
// belongs only to the landlord; a farmer win belongs to both farmers.
bool SeatWonSettlement(const CSettleResult &Result, int Seat);

// Memory-only eligibility for the post-hand sparkle trail. It is keyed by the
// current client id (connection), never by player name and never persisted. A
// new hand, leaving the seat, a disconnect or a map reset starts with none.
void ResetVictoryTrailEligibility(bool *pEligible, int ClientCount);
void ClearVictoryTrailEligibility(bool *pEligible, int ClientCount, int ClientId);
bool IsVictoryTrailEligible(const bool *pEligible, int ClientCount, int ClientId);
// Replaces any previous eligibility with the winning connected human seats of
// this settled hand. Seats without a connected human client award nobody.
void ReplaceVictoryTrailEligibility(bool *pEligible, int ClientCount, const CSettleResult &Result,
	int SeatCount, const int *pSeatClients, const bool *pSeatBots);

// Bitmask of CHARACTERFLAG_WEAPON_* inventory bits in CNetObj_DDNetCharacter.
// Cleared for fixed-view real characters so client-side weapon prediction
// never sees available weapons while CNetObj_Character::m_Weapon is -1.
int FixedViewHiddenWeaponFlags();

// Hides active weapon, ammo count and DDNet weapon inventory flags for real
// characters in non-walkable fixed views. Walkable rooms are left untouched.
void ApplyFixedViewWeaponSnapshot(bool WalkableRoom, int *pStockWeapon, int *pStockAmmoCount, int *pDDNetFlags);

// True when the controller allows a client to spawn a real character.
// Spectators and non-ingame (connecting/rejoining) clients must never spawn
// a character in any room.
bool CanSpawnControllerCharacter(bool ClientIngame, bool IsSpectatorTeam, bool IsSixup, bool SupportsMaxClients);

// True when a real character should keep walkable-room physical interaction
// (collision, hook/hammer/gun hits and weapons). Non-ingame or spectator-team
// characters are always neutralized so they can never collide invisibly.
bool IsWalkableCharacterInteraction(bool ClientIngame, bool IsSpectatorTeam, bool FlowWalkable);

// A pinned level is used when an operator selected 0..2. Value -1 means a
// uniform random level, chosen by the controller's private random stream.
EBotLevel ResolveBotLevel(int Override, uint32_t RandomBits);

enum class EItemKind : unsigned char
{
	EGG = 0,
	TOMATO,
	COUNT,
};
constexpr int EGG_PRICE = 0;
constexpr int TOMATO_PRICE = 0;
int ItemPrice(EItemKind Item);
const char *ItemToken(EItemKind Item);
const char *ItemSkinName(EItemKind Item);
const char *ItemEnglishName(EItemKind Item);
const char *ItemChineseName(EItemKind Item);
const char *ItemPriceLabel(EItemKind Item, ELanguage Language);

// Re-emit cadence for the overhead confetti effect while a human seat is
// delegated. CEffects::Confetti particles live 0.8s..1.2s (40..60 ticks at
// 50 Hz), so 45 ticks (0.9s) keeps the effect continuously visible with no
// silent gap and no sound spam.
constexpr int DELEGATE_EFFECT_INTERVAL_TICKS = 45;
bool ShouldEmitDelegateEffect(bool Delegated, bool Bot, bool Handoff, int SeatClientId, int LastEmitTick, int NowTick);

enum class EItemTargetKind : signed char
{
	NONE = -1,
	SEAT = 0,
	SPECTATOR,
};
struct CItemTarget
{
	EItemTargetKind m_Kind = EItemTargetKind::NONE;
	int m_Seat = -1;
	int m_ClientId = -1;
};

// A seated viewer can aim at the other two seats or one of the five listed
// watcher avatars; a spectator can aim at the three seats (skipping empty
// seats) or any other listed watcher avatar. Self and overflow are never
// targets.
CItemTarget ResolveItemTarget(int ViewerSeat, int SeatCount, int ViewerClientId, float TargetX, float TargetY,
	const bool *pSeatOccupied, const CSpectatorVisual *pSpectators, int SpectatorCount);
// Viewer-relative point of a thrown item along a linear path with a sine arc.
// A seat endpoint is given by Seat >= 0 (and SpectatorSlot == -1); a watcher
// endpoint is given by SpectatorSlot >= 0 (and Seat == -1). Returns false for
// invalid endpoints or a non-positive duration.
bool ResolveItemTrajectory(int ViewerSeat, int SeatCount, int FromSeat, int FromSpectatorSlot,
	int ToSeat, int ToSpectatorSlot, float Elapsed, float Duration, vec2 *pOut);

// Resolves the real client id hit by a thrown item so notifications only reach
// the target (and never bystanders). Seat targets require a connected non-bot,
// non-handoff human; spectator targets use TargetClient directly.
int ResolveItemTargetClientId(int TargetSeat, int TargetClient, int SeatClient,
	bool SeatBot, bool SeatHandoff, bool SeatConnected);

// Ticks the hover-triggered item wheel stays open after the cursor leaves both
// the target tee and the two option tees. 50 ticks per second matches the
// server tick rate.
constexpr int ITEM_WHEEL_LEAVE_TICKS = 3 * 50;

// Private per-viewer hover item wheel state. The wheel is open only while the
// cursor hovers a valid target tee or one of the two options, plus a 3 second
// grace window after leaving both.
struct CItemWheelState
{
	bool m_Active = false;
	EItemTargetKind m_TargetKind = EItemTargetKind::NONE;
	int m_TargetSeat = -1;
	int m_TargetClientId = -1;
	// Snapshot of target identity taken when the wheel opened. If the seat
	// owner, bot/handoff state, or display name changes, the wheel closes.
	int m_TargetSeatClient = -1;
	bool m_TargetSeatBot = false;
	bool m_TargetSeatHandoff = false;
	char m_aTargetName[MAX_NAME_LENGTH] = "";
	int m_LastHoverTick = -1;

	void Clear();
};

struct CItemWheelTargetInfo
{
	bool m_Valid = false;
	bool m_IsSpectator = false;
	int m_Seat = -1;
	int m_SpectatorSlot = -1;
	float m_TargetX = 0.0f;
	float m_TargetY = 0.0f;
};

// Validates that an open wheel still points at the same valid target and
// computes the target's viewer-relative position. Returns m_Valid = false when
// the target left, changed owner/name, became empty, or is the viewer itself.
CItemWheelTargetInfo ResolveActiveItemWheelTarget(const CItemWheelState &Wheel, int ViewerSeat, int SeatCount,
	int ViewerClientId, const bool *pSeatOccupied, const int *pSeatClients, const bool *pSeatBots,
	const bool *pSeatHandoffs, const CVisualIdentity *pSeatIdentities, const CSpectatorVisual *pSpectators,
	int SpectatorCount);

// Advances the hover-triggered item wheel state for one tick. Opening happens
// immediately on hover over a valid target; switching to another valid target
// also happens immediately. While the cursor stays on the target tee or on
// either wheel option, the wheel stays open; once both are left it closes after
// ITEM_WHEEL_LEAVE_TICKS.
void StepItemWheelHover(CItemWheelState &Wheel, int NowTick, bool Allowed, int ViewerSeat, int SeatCount,
	int ViewerClientId, float CursorX, float CursorY, const bool *pSeatOccupied, const int *pSeatClients,
	const bool *pSeatBots, const bool *pSeatHandoffs, const CVisualIdentity *pSeatIdentities,
	const CSpectatorVisual *pSpectators, int SpectatorCount);

// Effects are per viewer: a seat is rotated with the viewer, the watcher arc is
// fixed, and the lobby has its own thumbnail coordinates. Only real event
// geometry is calculated here; the server decides which native event to emit.
vec2 SeatEffectPosition(int ViewerSeat, int Seat, int SeatCount);
vec2 SpectatorEffectPosition(int SpectatorSlot);

// Progressive, allocation-free rollout allocation. Every root candidate is
// evaluated on the same world and with the same stream index before another
// stream is sampled. This prevents an early candidate from consuming the whole
// node budget while later candidates remain unevaluated.
struct CSearchSchedule
{
	int m_Stream = 0;
	int m_World = 0;
	int m_Candidate = 0;
	int m_Playout = 0;
};
bool NextSearchUnit(CSearchSchedule &Schedule, int Worlds, int Candidates, int Playouts);
int SearchTotalUnits(int Worlds, int Candidates, int Playouts);

} // namespace doudizhu

#endif
