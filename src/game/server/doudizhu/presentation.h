#ifndef GAME_SERVER_DOUDIZHU_PRESENTATION_H
#define GAME_SERVER_DOUDIZHU_PRESENTATION_H

#include "cards.h"
#include "resources.h"
#include "rules.h"
#include "session.h"

#include <engine/shared/protocol.h>

#include <cstdint>
#include <vector>

namespace doudizhu
{
// A projection is a pure function of the authoritative session and one viewer.
// It is the only place where seat relative geometry is computed, so a mapping
// error cannot also corrupt the rules state.
enum class EVisualRole : uint8_t
{
	AVATAR = 0,
	CARD_FACE,
	CARD_BACK,
	PLAYED_CARD,
	BUTTON,
	// One entry of the resource room grid. It is a plain picture of a skin: it is
	// never hit tested and never carries private information.
	RESOURCE_SKIN,
	// A read only tee that only exists to tell the viewer which key or mouse
	// action commits the current selection. It never takes part in hit testing.
	HINT,
	// The stand-in a spectator's chat is shown with. It carries the real name and
	// skin of the speaker but is never a player at the table.
	CHAT_HEAD,
	// A seat of the lobby thumbnail table. It is an avatar of the lobby view, not
	// of the playing table.
	LOBBY_AVATAR,
};

const char *VisualRoleName(EVisualRole Role);

// True for the roles whose display name is sent to the client. Cards, buttons
// and resource entries keep an empty name so no name plate covers them; a tee
// that represents a person keeps its name.
bool RoleShowsName(EVisualRole Role);

// Number of card backs a seat shows. The hand holds at most 20 cards and the
// exact hand size is public in Dou Dizhu, so every held card gets its own back.
constexpr int MAX_OPPONENT_BACKS = MAX_HAND_CARDS;

// Logical slots of the projected objects. These are public information: they
// are not network ids, because a snapshot may only carry ids below the limit of
// the receiving client, which is 128 for a current client but 16 or 64 for an
// old one. The caller maps every slot to an unused id per viewer.
//
// A projected object may reuse the id of a real client only when that client's
// own player object is suppressed for this viewer. The controller decides that
// per viewer; BuildVisualIdMap takes the resulting set of ids that must stay
// free.
struct CVisualId
{
	// Length of each fixed segment. The order is the allocation priority: when a
	// viewer has fewer free client ids than slots, the opponent card backs are
	// the first thing to disappear, and the interactive objects stay.
	static constexpr int OWN_CARDS = MAX_HAND_CARDS;
	static constexpr int PLAYED_CARDS = MAX_HAND_CARDS;
	static constexpr int BUTTONS = 4;
	static constexpr int HINTS = 1;
	// One lobby switch above every other seat, to turn a server driven seat
	// into an empty one and back.
	static constexpr int SEAT_TOGGLES = MAX_SEATS - 1;
	// Avatars of the table seats, of the lobby thumbnail and of every seat when
	// a spectator watches.
	static constexpr int AVATARS = MAX_SEATS;
	// Stand-ins for the chat of players whose real player object is suppressed
	// for this viewer. A small pool is enough: it is reused after a message has
	// been delivered and the identity had time to reach the client.
	static constexpr int CHAT_HEADS = 4;
	// One fan of backs per opponent, so a spectator sees every seat as a fan and
	// a seated viewer uses the two opponent segments.
	static constexpr int OPPONENT_BACK_SLOTS = MAX_SEATS - 1;
	static constexpr int OPPONENT_BACKS = OPPONENT_BACK_SLOTS * MAX_OPPONENT_BACKS;

	static constexpr int COUNT = OWN_CARDS + PLAYED_CARDS + BUTTONS + HINTS + SEAT_TOGGLES + AVATARS + CHAT_HEADS + OPPONENT_BACKS;
	static_assert(COUNT <= MAX_CLIENTS, "projected slots must fit the snapshot id space");

	static constexpr int OwnCard(int Index) { return Index; }
	static constexpr int PlayedCard(int Index) { return OWN_CARDS + Index; }
	static constexpr int Button(int Slot) { return OWN_CARDS + PLAYED_CARDS + Slot; }
	static constexpr int Hint() { return OWN_CARDS + PLAYED_CARDS + BUTTONS; }
	// Relative seat 1 upwards: relative seat 0 is the viewer, which has no switch.
	static constexpr int SeatToggle(int RelativeSeat) { return OWN_CARDS + PLAYED_CARDS + BUTTONS + HINTS + RelativeSeat - 1; }
	static constexpr int Avatar(int Seat) { return OWN_CARDS + PLAYED_CARDS + BUTTONS + HINTS + SEAT_TOGGLES + Seat; }
	static constexpr int ChatHead(int Index) { return OWN_CARDS + PLAYED_CARDS + BUTTONS + HINTS + SEAT_TOGGLES + AVATARS + Index; }
	// Relative seat 0 upwards. A seated viewer only uses 1 and 2, because relative
	// seat 0 is its own hand and shows faces; a spectator uses all three.
	static constexpr int OpponentBack(int RelativeSeat, int Index)
	{
		return OWN_CARDS + PLAYED_CARDS + BUTTONS + HINTS + SEAT_TOGGLES + AVATARS + CHAT_HEADS + RelativeSeat * MAX_OPPONENT_BACKS + Index;
	}

	// The resource room replaces the whole table for the viewer inside it, so its
	// entries borrow table slots instead of reserving a segment of their own. A
	// dedicated segment of 76 slots would push COUNT past MAX_CLIENTS.
	//
	// The four button slots stay out of the borrow: a view snaps its own buttons
	// in the same frame as the entries, so sharing them would put two objects on
	// one id. Borrowing is sound because the two projections are built for one
	// viewer in one snapshot and never coexist.
	static constexpr int RESOURCE_ENTRIES = RESOURCE_SKIN_COUNT;
	static_assert(RESOURCE_ENTRIES == RESOURCE_SKIN_COUNT, "one borrowed slot per resource skin");
	static constexpr int ResourceSlot(int Index)
	{
		if(Index < 0 || Index >= RESOURCE_ENTRIES)
			return -1;
		if(Index < OWN_CARDS)
			return OwnCard(Index);
		Index -= OWN_CARDS;
		if(Index < PLAYED_CARDS)
			return PlayedCard(Index);
		Index -= PLAYED_CARDS;
		if(Index < HINTS)
			return Hint();
		Index -= HINTS;
		if(Index < SEAT_TOGGLES)
			return SeatToggle(Index + 1);
		Index -= SEAT_TOGGLES;
		if(Index < AVATARS)
			return Avatar(Index);
		Index -= AVATARS;
		if(Index < CHAT_HEADS)
			return ChatHead(Index);
		Index -= CHAT_HEADS;
		return OpponentBack(Index / MAX_OPPONENT_BACKS, Index % MAX_OPPONENT_BACKS);
	}
	// The single button of the resource room. It sits on the middle button slot,
	// which no resource entry borrows.
	static constexpr int ResourceLoadButton() { return Button(1); }
	// Lobby flow buttons. JOIN only exists while a seat is free and the table is
	// still in its lobby; SPECTATE is always offered.
	static constexpr int LobbyJoinButton() { return Button(1); }
	static constexpr int LobbySpectateButton() { return Button(2); }
	// The only button a spectator can press.
	static constexpr int SpectatorLeaveButton() { return Button(1); }
};

// Fills pOutMap, which must hold CVisualId::COUNT entries, with one client id per
// logical slot. Ids in pReserved are skipped: that is the viewer itself and any
// object that is still sent through the stock path for this viewer. Everything
// else is available, because the controller suppresses the player objects of the
// other clients for this viewer.
void BuildVisualIdMap(const bool *pReserved, int ViewerClientId, int *pOutMap);

// Display identity of one seat, copied from the real player or generated for a
// server driven seat. The projection only reads it, so a client that disconnects
// keeps a readable name at the table until the hand ends.
struct CVisualIdentity
{
	bool m_Valid = false;
	char m_aName[MAX_NAME_LENGTH] = "";
	char m_aClan[MAX_CLAN_LENGTH] = "";
	int m_Country = -1;
	char m_aSkin[MAX_SKIN_LENGTH] = "";
	int m_UseCustomColor = 0;
	int m_ColorBody = 0;
	int m_ColorFeet = 0;
};

struct CVisualTee
{
	// Network id this object is snapped as, already mapped for the viewer.
	int m_Id = -1;
	// Logical slot the id was mapped from, -1 for the avatars of real seats.
	int m_Slot = -1;
	EVisualRole m_Role = EVisualRole::AVATAR;
	// Authoritative seat, or -1 for objects that belong to no seat.
	int m_Seat = -1;
	// Seat as seen by the viewer: 0 is the viewer, 1 and 2 are the others.
	int m_RelativeSeat = -1;
	// Index into the owning hand or the played card list, -1 otherwise.
	int m_CardIndex = -1;
	// World position and aim target, both in server world coordinates.
	float m_X = 0.0f;
	float m_Y = 0.0f;
	// Aim direction vector, in the same units the client uses for input
	// targets. Only the direction matters, the eyes follow it.
	float m_TargetX = 0.0f;
	float m_TargetY = 0.0f;
	int m_Emote = 0;
	// Short display texts, ASCII only and within the protocol limits. The name
	// is only sent for roles that represent a person, see RoleShowsName.
	char m_aName[MAX_NAME_LENGTH] = "";
	char m_aClan[MAX_CLAN_LENGTH] = "";
	char m_aSkin[MAX_SKIN_LENGTH] = "";
	int m_Country = -1;
	int m_UseCustomColor = 0;
	int m_ColorBody = 0;
	int m_ColorFeet = 0;
	// Scoreboard score. Card objects use it as the card ordinal, which leaks
	// nothing beyond what their own name already states.
	int m_Score = 0;
	// Freeze countdown window, in server ticks. Only an avatar of a seat that has
	// to act carries a non zero window; the client draws it as a progress bar
	// that shrinks until the deadline. Zero on both fields means no bar.
	int m_FreezeStart = 0;
	int m_FreezeEnd = 0;
};

struct CProjection
{
	std::vector<CVisualTee> m_Tees;
	// True when private information was suppressed for this viewer, which is
	// the case for spectators and demos.
	bool m_PublicOnly = false;
	int m_ViewerSeat = -1;
};

struct CProjectionInput
{
	// Client id to snap each avatar as, indexed by relative seat. Relative seat
	// 0 is the viewer itself for a table view, so it must be the viewer's own
	// client id; the other slots use a mapped id. -1 means not projected.
	int m_aAvatarId[MAX_SEATS] = {-1, -1, -1, -1};
	// Network id per logical slot, filled by BuildVisualIdMap for this viewer.
	int m_aVisualId[CVisualId::COUNT] = {};
	// Client id of the viewer the projection is built for. Needed because a
	// seat can be held by the server rather than by a client.
	int m_ViewerClientId = -1;
	// Number of seats the session actually runs. The lobby thumbnail must not
	// project a fourth chair: MAX_SEATS is the storage capacity, while the
	// third seat would overlap the middle one and show an empty identity.
	int m_SeatCount = 3;
	// Per authoritative seat: true when the server drives that seat.
	const bool *m_pSeatIsBot = nullptr;
	// Per authoritative seat display identity. A seat without a valid identity
	// falls back to a neutral avatar of the table.
	const CVisualIdentity *m_pSeatIdentity = nullptr;
	// Number of hand cards of the viewer that may be projected and hit tested.
	int m_VisibleHandCards = MAX_HAND_CARDS;
	// Seat whose turn it is, or -1.
	int m_ActingSeat = -1;
	// Publicly visible cards of the most recent play.
	const CCardList *m_pLastPlayCards = nullptr;
	int m_LastPlaySeat = -1;
	// Session tick at which the current play was made, or -1 when there is no
	// play to animate. Played cards slide from the owner towards the table.
	int m_LastPlayTick = -1;
	// Session tick of the snapshot being built, used as the animation clock.
	int m_SessionTick = 0;
	// Session tick the current phase started at. The dealing animation is timed
	// against it.
	int m_StateStartTick = 0;
	// Freeze countdown window per authoritative seat, already converted to
	// server ticks by the controller. Both are zero unless the seat has to act.
	int m_aFreezeStart[MAX_SEATS] = {};
	int m_aFreezeEnd[MAX_SEATS] = {};
	// Per authoritative seat aim target: a seat index, or -1 for own cards.
	const int *m_pLookTargetSeat = nullptr;
	// Selected card indices of the viewer, indexed in hand order.
	const bool *m_pSelected = nullptr;
	int m_SelectedCount = 0;
	// Button slots active this phase, and their labels. Slots are fixed so hit
	// testing stays stable across phases.
	bool m_aButtons[4] = {};
	const char *m_apButtonNames[4] = {};
	// True when the viewer is the seat that has to act right now, which is what
	// shows the commit hint and the countdown.
	bool m_ViewerActs = false;
	// Lobby AI switches, indexed by authoritative seat.
	bool m_SeatTogglesEnabled = false;
	bool m_aSeatToggleVisible[MAX_SEATS] = {};
	bool m_aSeatBotChoices[MAX_SEATS] = {};
	// True when the viewer sits in the resource room instead of at the table.
	bool m_ResourceRoomVisible = false;
	// Resource reveal progress, only read when m_ResourceRoomVisible is set.
	int m_ResourceVisible = 0;
	int m_ResourceSettled = 0;
	int m_ResourceElapsed = 0;
	// True when the viewer watches the table without a seat. The projection is
	// the public one, so no hand of any seat is read.
	bool m_SpectatorView = false;
	// True when the viewer stands in the lobby and sees the thumbnail table.
	bool m_LobbyVisible = false;
};

// Table geometry shared by projection and hit testing. All offsets are relative
// to the viewer's own anchor, which is the only point the client can reach with
// its aiming distance limit.
//
// The stock client cannot move its own tee away from the screen center: the
// camera follows the predicted local character and cl_dyncam is disabled by
// default, so the local tee is always centered. The composition therefore reads
// as looking over the table from behind: own cards below the centered avatar,
// the two opponents above it, and the played cards in between.
struct CLayout
{
	// The local tee cannot be moved away from the screen centre: the client
	// centers the camera on the predicted local character, and cl_dyncam is off.
	// OWN_Y therefore stays at the anchor, and the hand, the buttons and the
	// shared play row are pushed down instead, so the lower half of the
	// composition uses the space below the tee. Every clickable object stays
	// inside the 360 unit aiming radius.
	static constexpr float OWN_X = 0.0f;
	static constexpr float OWN_Y = 0.0f;
	// The opponents sit high above the local tee, because the tee itself is fixed
	// at the screen centre and its body covers everything around y = 0.
	static constexpr float OTHER_LEFT_X = -160.0f;
	static constexpr float OTHER_RIGHT_X = 160.0f;
	static constexpr float OTHER_Y = -260.0f;
	// The hand is laid out in rows so the whole 20 card hand fits inside the
	// client aiming radius. A single row of 20 cards at the old 58 unit step
	// would span more than a thousand units, well past cl_mouse_max_distance.
	static constexpr int HAND_CARDS_PER_ROW = 10;
	static constexpr float HAND_STEP_X = 36.0f;
	static constexpr float HAND_ROW_STEP_Y = 56.0f;
	// Centered so both rows share the same column positions.
	static constexpr float HAND_FIRST_X = -(HAND_CARDS_PER_ROW - 1) * HAND_STEP_X * 0.5f;
	// Pushed down from the tee. The far corner of the second row sits at
	// sqrt(162^2 + 256^2) = 303 units, still inside the aiming radius, and the
	// gap from the tee (110 units above the first row) gives the cards room.
	static constexpr float HAND_Y = 200.0f;
	static constexpr float HAND_SELECTED_LIFT = 26.0f;
	// Smaller than the column step so neighbouring cards do not share a hit
	// target; the hit test then picks the nearest card instead of the first.
	static constexpr float HAND_HIT_RADIUS = 22.0f;
	// Buttons sit above the first hand row. The gap to the nearest hand centre
	// (HAND_Y = 200) is 110 units, which is larger than HAND_HIT_RADIUS +
	// BUTTON_HIT_RADIUS = 64, so a button press can never select a card and a
	// card click can never press a button.
	static constexpr float BUTTON_Y = 90.0f;
	static constexpr float BUTTON_SPACING = 96.0f;
	static constexpr float BUTTON_HIT_RADIUS = 42.0f;
	// Every play lands on one centred row above the local tee: the table is the
	// middle of the screen, not a spot next to the seat that played, and it has
	// to clear the tee body that sits on the screen centre at y = 0.
	//
	// Rendered bodies are 64 units tall, so the tee covers [-32, 32] and a card
	// covers [y - 32, y + 32]. The row therefore has to satisfy
	// y + 32 < -32 (clear of the tee) and y - 32 > OTHER_Y + 106 (clear of the
	// second row of opponent backs, which is the lowest back row). That leaves
	// -122 < y < -64; -100 sits in the middle of the window.
	static constexpr float TABLE_CENTER_Y = -100.0f;
	static constexpr float TABLE_CARD_STEP_X = 34.0f;
	// The AI switch of an opponent hovers just above its avatar. At
	// sqrt(160^2 + 316^2) = 354 units it stays inside the 360 unit aiming radius,
	// so the switch is clickable with the default cursor distance.
	static constexpr float SEAT_TOGGLE_OFFSET_Y = -56.0f;
	// The commit hint sits on the button line, far to the right. It is read only
	// and never hit tested, so it only has to stay inside the aiming radius and
	// out of the card faces: 313 units from the origin.
	static constexpr float HINT_X = 300.0f;
	static constexpr float HINT_Y = 90.0f;

	// Dealt cards fly from the table centre before they settle on a hand or on
	// the table, so the shuffle reads as a pile in the middle of the screen.
	static constexpr float DEAL_ORIGIN_X = 0.0f;
	static constexpr float DEAL_ORIGIN_Y = -100.0f;

	// Lobby thumbnail table. It sits above the local tee, far enough that the
	// body of the tee does not cover it, and the three seat avatars stand on its
	// far side so the viewer reads them as sitting around it.
	static constexpr float LOBBY_TABLE_Y = -150.0f;
	static constexpr float LOBBY_SEAT_X = 150.0f;
	static constexpr float LOBBY_SEAT_Y = -205.0f;
	static constexpr float LOBBY_SEAT_MIDDLE_Y = -250.0f;

	static void SeatOffset(int RelativeSeat, float *pX, float *pY);
	static void LobbySeatOffset(int Seat, float *pX, float *pY);
	static void LobbySeatToggleOffset(int Seat, float *pX, float *pY);
	static void HandCardOffset(int Index, bool Selected, float *pX, float *pY);
	static void ButtonOffset(int Button, float *pX, float *pY);
	// Index inside a play of Count cards. Every play is centred on the table,
	// whatever seat played it, so only the count matters.
	static void TableCardOffset(int Index, int Count, float *pX, float *pY);
	// Opponent card backs use the same two row grid as the own hand, so twenty
	// backs stay a compact block instead of a line wider than the screen.
	static void OpponentBackOffset(int RelativeSeat, int Index, int Count, float *pX, float *pY);
	// Lobby AI switch above a seat of the thumbnail.
	static void SeatToggleOffset(int RelativeSeat, float *pX, float *pY);
	// Resource room grid. 17 columns keep a 76 entry list on five rows, and the
	// block sits above the tee, which the client keeps on the screen centre.
	// The lowest row clears the tee body ([y-32, y+32] around the centre), and
	// the button row at BUTTON_Y is well below the grid, so nothing covers a
	// click.
	static constexpr int RESOURCE_COLUMNS = 17;
	static constexpr float RESOURCE_STEP_X = 52.0f;
	static constexpr float RESOURCE_STEP_Y = 54.0f;
	static constexpr float RESOURCE_FIRST_X = -(RESOURCE_COLUMNS - 1) * RESOURCE_STEP_X * 0.5f;
	static constexpr float RESOURCE_FIRST_Y = -336.0f;
	static void ResourceSkinOffset(int Index, int Count, float *pX, float *pY);
};

// Relative seat as seen by a viewer: 0 is the viewer itself, then the table is
// traversed in authoritative seat order, so the mapping is a pure rotation.
int RelativeSeat(int Seat, int ViewerSeat, int SeatCount);

// Builds the projection for one viewer. ViewerSeat < 0 produces a public only
// projection with no private cards, for spectators and demos.
CProjection BuildProjection(const CTableSession &Session, int ViewerSeat, const CProjectionInput &Input);

// Builds the resource room, which replaces the whole table for one viewer: the
// skins of the manifest that have already appeared plus the room button enabled
// in Input. It reads no session state, so a client can prepare before it takes
// a seat.
CProjection BuildResourceProjection(const CProjectionInput &Input);

// Builds the lobby thumbnail: the three seats of the table as small avatars
// with their real identity and the lobby buttons. No card of any hand is read.
CProjection BuildLobbyProjection(const CProjectionInput &Input);

// Direction vector that makes a projected tee look at the given relative seat.
void LookDirection(int FromRelativeSeat, int ToRelativeSeat, float *pTargetX, float *pTargetY);

// Hit testing in viewer relative space. Returns the hand index, the button
// index, or -1. The target is already viewer relative and inside the client
// aiming distance limit.
int HitTestHandCard(const CProjectionInput &Input, int HandSize, float TargetX, float TargetY);
int HitTestButton(const CProjectionInput &Input, float TargetX, float TargetY);
// Lobby AI switch hit test: returns the authoritative seat of the switch under
// the target, or -1. Only switches that are offered to this viewer are tested.
int HitTestSeatToggle(const CProjectionInput &Input, int ViewerSeat, int SeatCount, float TargetX, float TargetY);
// Lobby thumbnail switch hit test, same contract but on the lobby layout.
int HitTestLobbyToggle(const CProjectionInput &Input, int SeatCount, float TargetX, float TargetY);

} // namespace doudizhu

#endif // GAME_SERVER_DOUDIZHU_PRESENTATION_H
