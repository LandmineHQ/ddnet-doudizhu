#ifndef GAME_SERVER_DOUDIZHU_PRESENTATION_H
#define GAME_SERVER_DOUDIZHU_PRESENTATION_H

#include "bot.h"
#include "cards.h"
#include "localization.h"
#include "resources.h"
#include "rules.h"
#include "session.h"
#include "verification.h"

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
	// One of the three bottom cards, either still face down on the table or on its
	// way into the landlord's hand. It never carries a name; the skin is the card.
	BOTTOM_CARD,
	// The identity of an opponent, drawn with the fully transparent skin so only
	// the name plate is visible. It is a label, not a person: the real name stays
	// on the seat avatar.
	SEAT_LABEL,
	// A spectator shown at the side of the table. It is a public view of an
	// actually connected spectator, not a seat of the card game.
	SPECTATOR_AVATAR,
	// One card of the verification room: either one of the eight candidates or
	// one of the four cards of the code. Both are plain faces; the role exists so
	// the code row can be told apart from the candidates in a dump.
	CODE_CARD,
	// One of the two countryball options of the entry language selection room.
	// It carries a readable name (the language name) and its countryball skin.
	LANGUAGE_OPTION,
	// One of the two hover-triggered item wheel options (egg or tomato). It
	// carries an empty name and the shared item skin, and is only projected for
	// the one viewer whose cursor hovers a valid target.
	ITEM_OPTION,
};

const char *VisualRoleName(EVisualRole Role);

// True for the roles whose display name is sent to the client. Cards, buttons
// and resource entries keep an empty name so no name plate covers them; a tee
// that represents a person keeps its name.
bool RoleShowsName(EVisualRole Role);

// True for the messages the server sends as a private message of the "system"
// author. They are the only lines that are delivered without the receiver having
// to accept whispers, because they are guidance of this game type and not chat
// between two players.
bool IsSystemWhisperTeam(int Team);

// Number of card backs a seat shows. The hand holds at most 20 cards and the
// exact hand size is public in Dou Dizhu, so every held card gets its own back.
constexpr int MAX_OPPONENT_BACKS = MAX_HAND_CARDS;

// A Dou Dizhu table is fixed at three seats. `MAX_SEATS` is only the storage
// capacity of the seat array, so every constant and every identity that depends
// on the real table derives from this one instead.
constexpr int TABLE_SEATS = 3;

// Ticks the three bottom cards take to fly from the table centre into the
// landlord's hand once the 3 second display hold ends and they are delivered.
constexpr int BOTTOM_CARD_FLIGHT_TICKS = 16;

// Logical slots of the projected objects. These are public information: they
// are not network ids, because a snapshot may only carry ids below the limit of
// the receiving client, which is 128 for a current client but 16 or 64 for an
// old one. The caller maps every slot to an unused id per viewer.
//
// A projected object must never reuse the id of an ingame real client: every
// real player keeps its stock player object in every snapshot, so a duplicate
// ClientInfo or PlayerInfo would replace that person's own entry. The controller
// reserves every occupied client id and maps only the slots the current view can
// project.
struct CVisualId
{
	// Length of each fixed segment. The order is the allocation priority: when a
	// viewer has fewer free client ids than slots, the opponent card backs are
	// the first thing to disappear, and the interactive objects stay.
	static constexpr int OWN_CARDS = MAX_HAND_CARDS;
	static constexpr int PLAYED_CARDS = MAX_HAND_CARDS;
	static constexpr int BUTTONS = 4;
	static constexpr int HINTS = 1;
	// The three bottom cards of the hand. They exist as their own segment because
	// they are public objects: three backs in the middle before the landlord is
	// known, then three faces on their way into the landlord's hand.
	static constexpr int BOTTOM_CARDS = 3;
	// Identity labels of the seats. A seated viewer labels its opponents, so with
	// the three seat table it needs two.
	static constexpr int SEAT_LABELS = TABLE_SEATS - 1;
	// The table's own LEAVE button. It is a separate object rather than a fifth
	// phase button, because the four phase slots are all used by BIDDING.
	static constexpr int TABLE_LEAVES = 1;
	// The delegated-mode Auto/Resume button of a seated viewer. It borrows the
	// first opponent-back slot: a seated viewer's own relative seat shows card
	// faces, not opponent backs in slot OpponentBack(0, 0), while spectator and
	// lobby views never show this button. That keeps COUNT unchanged.
	static constexpr int DELEGATE_BUTTONS = 1;
	// One lobby switch above every other seat, to turn a server driven seat
	// into an empty one and back. The lobby indexes them by `Seat + 1`, so a
	// three seat table needs three of them.
	static constexpr int SEAT_TOGGLES = TABLE_SEATS;
	// Avatars of the table seats, of the lobby thumbnail and of every seat when
	// a spectator watches. The table is fixed at three seats, so three avatars are
	// enough even though MAX_SEATS reserves storage for four.
	static constexpr int AVATARS = TABLE_SEATS;
	// Stand-ins for server authored private messages and for any speaker whose
	// real player object is not snapped for this viewer. All kinds share this one
	// segment and the same queue: a slot carries one identity at a time, so the
	// author of a line has to own an id of the snapshot like any other speaker. No
	// projection of the table, the lobby, the verification room or the resource
	// room uses these slots, which is what keeps the identity off every card and
	// avatar.
	//
	// A small pool is enough: it is reused after a message has been delivered and
	// the identity had time to reach the client.
	static constexpr int CHAT_HEADS = 4;
	// One fan of backs per seat, so a spectator sees every seat as a fan and a
	// seated viewer uses the two opponent segments.
	static constexpr int OPPONENT_BACK_SLOTS = TABLE_SEATS;
	static constexpr int OPPONENT_BACKS = OPPONENT_BACK_SLOTS * MAX_OPPONENT_BACKS;
	// Side positions of the spectator view: an outer arc around the table, so the
	// watchers read as a ring behind the seats instead of two straight columns
	// beside it. Three on the left and three on the right, mirror images of each
	// other. The first five carry real spectators and the sixth, the lowest on the
	// right, is the overflow indicator; a seventh position closes the arc on the
	// axis and is reserved geometry that never carries an object. Only six objects
	// are ever projected, which is why the slot segment is six wide and not seven.
	static constexpr int SPECTATOR_POSITIONS = 7;
	static constexpr int SPECTATOR_OVERFLOW = 5;
	static constexpr int SPECTATOR_SLOTS = 6;
	static constexpr int SPECTATORS_SHOWN = 5;

	static constexpr int COUNT = OWN_CARDS + PLAYED_CARDS + BUTTONS + HINTS + BOTTOM_CARDS + SEAT_LABELS + TABLE_LEAVES +
		SEAT_TOGGLES + AVATARS + CHAT_HEADS + SPECTATOR_SLOTS + OPPONENT_BACKS;
	static_assert(COUNT <= MAX_CLIENTS, "projected slots must fit the snapshot id space");

	static constexpr int OwnCard(int Index) { return Index; }
	static constexpr int PlayedCard(int Index) { return OWN_CARDS + Index; }
	static constexpr int Button(int Slot) { return OWN_CARDS + PLAYED_CARDS + Slot; }
	static constexpr int Hint() { return OWN_CARDS + PLAYED_CARDS + BUTTONS; }
	static constexpr int BottomCard(int Index) { return OWN_CARDS + PLAYED_CARDS + BUTTONS + HINTS + Index; }
	static constexpr int SeatLabel(int RelativeSeat)
	{
		return OWN_CARDS + PLAYED_CARDS + BUTTONS + HINTS + BOTTOM_CARDS + RelativeSeat - 1;
	}
	// The label of the viewer's own seat. There is no dedicated slot: the two
	// seat label slots belong to the opponents, and extending the segment would
	// push COUNT past MAX_CLIENTS. The slot of the first lobby AI switch is free
	// in both table views (a seated viewer and a spectator disable the switches),
	// so the own label borrows it. A lobby projection never builds a seat label,
	// which is why the same number can carry the switch there.
	static constexpr int SelfSeatLabel() { return SeatToggle(1); }
	static constexpr int TableLeave() { return OWN_CARDS + PLAYED_CARDS + BUTTONS + HINTS + BOTTOM_CARDS + SEAT_LABELS; }
	// Relative seat 1 upwards: relative seat 0 is the viewer, which has no switch.
	static constexpr int SeatToggle(int RelativeSeat)
	{
		return OWN_CARDS + PLAYED_CARDS + BUTTONS + HINTS + BOTTOM_CARDS + SEAT_LABELS + TABLE_LEAVES + RelativeSeat - 1;
	}
	static constexpr int Avatar(int Seat)
	{
		return OWN_CARDS + PLAYED_CARDS + BUTTONS + HINTS + BOTTOM_CARDS + SEAT_LABELS + TABLE_LEAVES + SEAT_TOGGLES + Seat;
	}
	static constexpr int ChatHead(int Index)
	{
		return OWN_CARDS + PLAYED_CARDS + BUTTONS + HINTS + BOTTOM_CARDS + SEAT_LABELS + TABLE_LEAVES + SEAT_TOGGLES + AVATARS + Index;
	}
	// The spectator view is the one view with its own separate segment. A seated
	// view never projects these objects, so the segment does not collide with a
	// card, a button or an avatar of the same frame.
	//
	// It is allocated before the opponent backs on purpose: a full server has fewer
	// free client ids than slots, and the map hands out ids in this order, so the
	// watchers of a full table stay visible while the card backs, which are the
	// least important segment, are the ones that disappear.
	static constexpr int Spectator(int Index)
	{
		return OWN_CARDS + PLAYED_CARDS + BUTTONS + HINTS + BOTTOM_CARDS + SEAT_LABELS + TABLE_LEAVES +
			SEAT_TOGGLES + AVATARS + CHAT_HEADS + Index;
	}
	// Relative seat 0 upwards. A seated viewer only uses 1 and 2, because relative
	// seat 0 is its own hand and shows faces; a spectator uses all three.
	static constexpr int OpponentBack(int RelativeSeat, int Index)
	{
		return OWN_CARDS + PLAYED_CARDS + BUTTONS + HINTS + BOTTOM_CARDS + SEAT_LABELS + TABLE_LEAVES + SEAT_TOGGLES + AVATARS + CHAT_HEADS +
			SPECTATOR_SLOTS + RelativeSeat * MAX_OPPONENT_BACKS + Index;
	}
	static constexpr int DelegateButton() { return OpponentBack(0, 0); }
	// The two hover-triggered item wheel options (egg at index 0, tomato at 1).
	// They borrow the second and third lobby AI switch slots: both table views
	// disable the lobby switches (and the first switch slot already carries the
	// viewer's own seat label), so the two slots stay free in SEATED and
	// SPECTATOR. They live in the UI head tier right below DelegateButton(), so
	// the wheel draws above avatars, spectators, cards and phase buttons without
	// adding a segment to COUNT.
	static constexpr int ITEM_WHEEL_OPTIONS = 2;
	static constexpr int ItemWheelOption(int Index) { return SeatToggle(Index + 2); }

	// The resource room replaces the whole table for the viewer inside it, so its
	// entries borrow table slots instead of reserving a segment of their own. A
	// dedicated segment of 80 slots would push COUNT past MAX_CLIENTS.
	//
	// Two groups stay out of the borrow. The four button slots, because a view
	// snaps its own buttons in the same frame as the entries, so sharing them
	// would put two objects on one id. The four chat stand-in slots, because the
	// server authored private messages run through the same queue in every flow:
	// a resource picture on a chat slot would take the id the identity of a
	// waiting line is written to, and the client would then print that line under
	// the name of a skin. The borrowed range therefore runs over the hand, played,
	// hint, bottom card, seat label, table leave, toggle and avatar segments into
	// the spectator row and the opponent backs. Borrowing is sound because the two
	// projections are built for one viewer in one snapshot and never coexist.
	static constexpr int RESOURCE_ENTRIES = RESOURCE_LANGUAGE_SKIN_COUNT;
	static_assert(RESOURCE_ENTRIES == RESOURCE_LANGUAGE_SKIN_COUNT, "one borrowed slot per language resource skin");
	static_assert(RESOURCE_ENTRIES <= COUNT - BUTTONS - CHAT_HEADS,
		"the resource grid and the chat stand-ins must fit the borrowed range");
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
		if(Index < BOTTOM_CARDS)
			return BottomCard(Index);
		Index -= BOTTOM_CARDS;
		if(Index < SEAT_LABELS)
			return SeatLabel(Index + 1);
		Index -= SEAT_LABELS;
		if(Index < TABLE_LEAVES)
			return TableLeave();
		Index -= TABLE_LEAVES;
		if(Index < SEAT_TOGGLES)
			return SeatToggle(Index + 1);
		Index -= SEAT_TOGGLES;
		if(Index < AVATARS)
			return Avatar(Index);
		Index -= AVATARS;
		if(Index < SPECTATOR_SLOTS)
			return Spectator(Index);
		Index -= SPECTATOR_SLOTS;
		return OpponentBack(Index / MAX_OPPONENT_BACKS, Index % MAX_OPPONENT_BACKS);
	}
	// The single button of the resource room. It sits on the middle button slot,
	// which no resource entry borrows.
	static constexpr int ResourceLoadButton() { return Button(1); }
	// The three short hint lines above that button. `ResourceSlot` borrows every
	// segment except the four button and the four chat stand-in slots, so
	// Button(0), Button(2) and Button(3) are free while the room is drawn and can
	// carry the hints without a new segment. Button(1) stays the room action, so a
	// hint never shares an id with LOAD or VERIFY.
	static constexpr int ResourceHint(int Index)
	{
		return Index == 0 ? Button(0) : (Index == 1 ? Button(2) : Button(3));
	}
	static constexpr int RESOURCE_HINTS = 3;
	// The two countryball options of the entry language selection room: left
	// (China, 中文) and right (USA, English). They borrow Button(0) and Button(1),
	// which no resource entry, hint or chat stand-in slot shares.
	static constexpr int LANGUAGE_OPTIONS = 2;
	static_assert(LANGUAGE_OPTIONS <= BUTTONS, "two language options fit the button slots");
	static constexpr int LanguageOption(int Index)
	{
		if(Index < 0 || Index >= LANGUAGE_OPTIONS)
			return -1;
		return Button(Index);
	}
	// The verification room borrows slots the same way the resource room does.
	// The eight candidates take the hand segment, the four code cards the played
	// segment, one button the CONFIRM press, and four read only text objects the
	// hint, both seat label slots and the table LEAVE slot. None of them shares a
	// frame with another object, because the verification view replaces the
	// whole table for its viewer.
	//
	// The candidates take the lowest slots on purpose: they are what the viewer
	// clicks, so they keep their ids even when a crowded server has fewer free
	// ids than slots. A missing text line then costs a label, not a click.
	static constexpr int VerificationCandidate(int Index) { return OwnCard(Index); }
	static constexpr int VerificationCodeCard(int Index) { return PlayedCard(Index); }
	static constexpr int VerificationConfirm() { return Button(1); }
	// Four text objects: the three sections of the instruction and the status
	// line that says whether the previous attempt failed.
	static constexpr int VerificationPrompt() { return Hint(); }
	static constexpr int VerificationStatus(int Index) { return SeatLabel(Index + 1); }
	// The last text object sits on the table LEAVE slot, which no verification
	// object uses because the room replaces the table entirely.
	static constexpr int VerificationObjective() { return TableLeave(); }
	// The lobby and resource flow buttons. JOIN exists while a seat is free and
	// the table is still in its lobby, and it is also the confirmation that ends
	// the resource room; SPECTATE is always offered in the lobby.
	static constexpr int LobbyJoinButton() { return Button(1); }
	static constexpr int LobbySpectateButton() { return Button(2); }
	// The only button a spectator can press.
	static constexpr int SpectatorLeaveButton() { return Button(1); }
};

// The two item wheel options borrow Key slots 2 and 3 of the lobby AI switch
// range, which are never projected in the seated or spectator table views.
static_assert(CVisualId::ItemWheelOption(0) == CVisualId::SeatToggle(2) &&
	CVisualId::ItemWheelOption(1) == CVisualId::SeatToggle(3),
	"item wheel options must borrow the free lobby switch slots");
static_assert(CVisualId::ItemWheelOption(0) != CVisualId::SelfSeatLabel(),
	"item wheel options must not collide with the own seat label");

// Highest logical slot the resource room view needs a mapped id for: its 84
// borrowed grid entries, the room button, the three hint lines and the four
// chat stand-in slots. The per-view allowed set maps only these slots, while
// every ingame real client id stays reserved for the stock player object. The
// limit is derived from the slot functions instead of written down, so a change
// of the layout can never silently invalidate it.
//
// These live outside CVisualId on purpose: a constexpr member function cannot be
// called in a constant expression while its own class is still incomplete, which
// is exactly what a static_assert inside the class would need.
constexpr int MaxResourceViewSlot()
{
	int MaxSlot = CVisualId::ChatHead(CVisualId::CHAT_HEADS - 1);
	if(CVisualId::ResourceLoadButton() > MaxSlot)
		MaxSlot = CVisualId::ResourceLoadButton();
	for(int Index = 0; Index < CVisualId::RESOURCE_HINTS; Index++)
	{
		if(CVisualId::ResourceHint(Index) > MaxSlot)
			MaxSlot = CVisualId::ResourceHint(Index);
	}
	for(int Index = 0; Index < CVisualId::RESOURCE_ENTRIES; Index++)
	{
		if(CVisualId::ResourceSlot(Index) > MaxSlot)
			MaxSlot = CVisualId::ResourceSlot(Index);
	}
	return MaxSlot;
}
// Same for the lobby: the three seat avatars, JOIN, SPECTATE, the three AI
// switches and the four chat stand-in slots.
constexpr int MaxLobbyViewSlot()
{
	int MaxSlot = CVisualId::ChatHead(CVisualId::CHAT_HEADS - 1);
	if(CVisualId::LobbyJoinButton() > MaxSlot)
		MaxSlot = CVisualId::LobbyJoinButton();
	if(CVisualId::LobbySpectateButton() > MaxSlot)
		MaxSlot = CVisualId::LobbySpectateButton();
	for(int Seat = 0; Seat < TABLE_SEATS; Seat++)
	{
		if(CVisualId::Avatar(Seat) > MaxSlot)
			MaxSlot = CVisualId::Avatar(Seat);
		if(CVisualId::SeatToggle(Seat + 1) > MaxSlot)
			MaxSlot = CVisualId::SeatToggle(Seat + 1);
	}
	return MaxSlot;
}
constexpr int RESOURCE_REQUIRED_SLOTS = MaxResourceViewSlot() + 1;
constexpr int LOBBY_REQUIRED_SLOTS = MaxLobbyViewSlot() + 1;
static_assert(RESOURCE_REQUIRED_SLOTS <= CVisualId::COUNT, "the resource room slots must fit CVisualId");
static_assert(LOBBY_REQUIRED_SLOTS <= CVisualId::COUNT, "the lobby slots must fit CVisualId");
// Maximum number of other real players of the same walkable room whose
// characters can be forwarded to one viewer. The cap keeps the visible peer set
// identical for every viewer of the room. Projected objects now reserve every
// ingame real client id and map only the current view's slots, so this cap only
// limits character visibility; the arithmetic stays derived from the slot layout
// so the documented room budgets remain pinned.
constexpr int MAX_RESOURCE_ROOM_PEERS = MAX_CLIENTS - 1 - RESOURCE_REQUIRED_SLOTS;
constexpr int MAX_LOBBY_ROOM_PEERS = MAX_CLIENTS - 1 - LOBBY_REQUIRED_SLOTS;
static_assert(MAX_RESOURCE_ROOM_PEERS > 0, "the resource room must have room for peers");
static_assert(MAX_LOBBY_ROOM_PEERS > 0, "the lobby must have room for peers");

// Which kind of view a viewer is looking at, for the per-view slot set.
enum class EVisualView : uint8_t
{
	SEATED = 0,
	SPECTATOR,
	LOBBY,
	RESOURCE,
	VERIFICATION,
	LANGUAGE,
};

// True when the view uses Avatar/Spectator slots to render people behind cards
// and buttons. RESOURCE borrows those slots for its skin grid and keeps slot order.
constexpr bool ViewProjectsPeople(EVisualView View)
{
	return View == EVisualView::SEATED || View == EVisualView::SPECTATOR || View == EVisualView::LOBBY;
}

// Fills pAllowed, which must hold CVisualId::COUNT entries, with true for every
// logical slot the given view can project. Unused table slots stay false so they
// do not consume client ids that belong to real players in the scoreboard.
void BuildAllowedVisualSlots(EVisualView View, int ViewerSeat, int SeatCount, bool *pAllowed);

// Fills pOutMap, which must hold CVisualId::COUNT entries, with one client id per
// allowed logical slot. Ids in pReserved and ViewerClientId itself are skipped:
// every ingame real client keeps its stock player object under its own id.
//
// Selection priority keeps head slots ahead of tail slots (opponent card backs)
// so crowding only drops tail backs. Among the kept slots, ids are anchored to
// the high end of the free pool in ascending draw order:
//   - When PeopleBehindCards is true, Avatar/Spectator slots are placed lowest
//     so they render behind cards and buttons, tail opponent card backs sit in
//     the middle so they overlap opponent avatars cleanly, and remaining UI/head
//     slots stay at the very top (immune to low-id player joins/leaves).
//   - When PeopleBehindCards is false (e.g. RESOURCE borrowing Avatar/Spectator
//     slots for its grid), head slots remain above tail slots in slot order.
void BuildVisualIdMapForSlots(const bool *pReserved, const bool *pAllowed, int ViewerClientId, int *pOutMap, bool PeopleBehindCards = true);

// Fills pOutMap, which must hold CVisualId::COUNT entries, with one client id per
// logical slot. Ids in pReserved are skipped. This is the all-slots wrapper over
// BuildVisualIdMapForSlots, kept for callers that do not restrict the view.
void BuildVisualIdMap(const bool *pReserved, int ViewerClientId, int *pOutMap);

// True when OtherClientId is among the MaxPeers lowest eligible ids of the room,
// not counting ViewerClientId itself. SnapCharacter forwards exactly those
// peers' characters, so every viewer of a room sees the same visible subset.
bool IsRoomPeerVisible(const bool *pEligible, int ViewerClientId, int OtherClientId, int MaxPeers);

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

// Continuous aim point in the aiming seat's own viewer-relative table frame.
// It can sit on any seat of the triangle, between two seats, or outside the
// table: the triangle barycentric interpolation maps the same continuous point
// into every viewer's projected frame.
struct CSeatLookTarget
{
	bool m_Valid = false;
	float m_X = 0.0f;
	float m_Y = 0.0f;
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
	// Display only pose fields, copied from the spectator's own input. They never
	// drive the real character, which stays pinned and neutralised.
	int m_Direction = 0;
	int m_Jumped = 0;
	int m_Weapon = -1;
	int m_AttackTick = 0;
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

// Display identity of the server authored private messages. The client prints
// the name of the snapshot client that the message names, so the sender has to
// be a real snapshot identity rather than a name written into the text. The
// identity is localized per receiver: a Chinese client reads 系统, every other
// client reads system.
CVisualIdentity SystemAuthorIdentity(ELanguage Language);

// One real spectator as the projection shows it. It carries the identity and
// the visible pose of that client, never a card of any hand.
struct CSpectatorVisual
{
	// Real client the object stands for. Used by the server for emoticon routing
	// and never written to the snapshot.
	int m_ClientId = -1;
	CVisualIdentity m_Identity;
	float m_TargetX = 0.0f;
	float m_TargetY = 1.0f;
	// Authoritative seat this watcher is aiming at, -1 when the cursor does not
	// single one out. It is resolved from the watcher's own aim vector once, so
	// every viewer projects the same decision; the direction a viewer draws is
	// then rebuilt from its own geometry (see SpectatorLookDirection).
	int m_LookSeat = -1;
	// Continuous aim point of the watcher in table space (canonical viewer = -1),
	// including points between seats or outside the table. When set, every viewer
	// maps it through the same triangle affine transform instead of snapping to
	// a seat.
	bool m_HasLookPoint = false;
	float m_LookX = 0.0f;
	float m_LookY = 0.0f;
	int m_Direction = 0;
	int m_Jumped = 0;
	int m_Weapon = -1;
	int m_Emote = 0;
	int m_AttackTick = 0;
	// Bean total of this watcher. The spectator list is a list of people, so it
	// shows the same long lived score the table avatars do rather than a position
	// number.
	int64_t m_Points = 0;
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
	int m_SeatCount = TABLE_SEATS;
	// Per authoritative seat: true when the server drives that seat.
	const bool *m_pSeatIsBot = nullptr;
	// Per authoritative seat display identity. A seat without a valid identity
	// falls back to a neutral avatar of the table.
	const CVisualIdentity *m_pSeatIdentity = nullptr;
	// Per authoritative seat score as the scoreboard shows it. The table score of
	// the session is a running result of this table only, while the bean total of
	// a player outlives the table, so the controller fills this with the long
	// lived value. Null means the projection keeps the session score.
	const int64_t *m_pSeatPoints = nullptr;
	// Per authoritative seat eye emote, determined by the seat holder's
	// character (`CCharacter::DetermineEyeEmote`) or EMOTE_NORMAL. Null keeps
	// every avatar neutral.
	const int *m_pSeatEmotes = nullptr;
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
	// The three bottom cards, public only once the landlord is known. The
	// projection reads the card values only after LandlordSeat >= 0, so a viewer
	// can never learn them while they are still face down.
	const CCardList *m_pBottomCards = nullptr;
	// Session tick the landlord was determined at, or -1. Times the reveal
	// animation of the bottom cards.
	int m_LandlordAssignedTick = -1;
	// Session tick the bottom cards entered the landlord's hand, or -1 before
	// delivery. Times the flight into the landlord's hand.
	int m_BottomDeliveredTick = -1;
	// True for a seated viewer, which gets the table's own LEAVE button.
	bool m_TableLeaveEnabled = false;
	// True for a human seated viewer, which gets the Auto/Resume delegate
	// button. The label is the English button label token ("Auto" or "Resume").
	bool m_DelegateButtonEnabled = false;
	const char *m_pDelegateButtonLabel = "Auto";
	// Per authoritative seat aim target: a seat index, or -1 for own cards.
	const int *m_pLookTargetSeat = nullptr;
	// Per authoritative seat continuous aim point (triangle-linear interpolation).
	// Takes precedence over m_pLookTargetSeat when valid for that seat.
	const CSeatLookTarget *m_pLookTarget = nullptr;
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
	// True when the viewer stands in the entry language selection room.
	bool m_LanguageRoomVisible = false;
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
	// Private hover-triggered item wheel (egg and tomato) of a table viewer.
	// Only the viewer whose cursor hovers a valid target fills these; every
	// other snapshot leaves them cleared.
	bool m_ItemWheelVisible = false;
	bool m_ItemWheelTargetIsSpectator = false;
	int m_ItemWheelTargetSeat = -1;
	int m_ItemWheelTargetSpectatorSlot = -1;
	// True when the viewer answers the card code. The pointer is the challenge of
	// this one client; every other view leaves it null, so a code card can never
	// leak into a table, lobby or spectator snapshot.
	bool m_VerificationVisible = false;
	const CVerificationChallenge *m_pVerification = nullptr;
	// Language of this viewer's own texts. Cards, buttons, names and the skin
	// names never change with it; only the labels the mod itself writes do.
	ELanguage m_Language = ELanguage::EN;
	// Total number of spectators, of which at most SPECTATORS_SHOWN are listed.
	int m_SpectatorCount = 0;
	CSpectatorVisual m_aSpectators[CVisualId::SPECTATORS_SHOWN];
};

// Clears every non-table view flag and view-only payload on Input so a shared
// CProjectionInput can never leak verification/lobby/resource/language/spectator
// state into another viewer's projection or hit test.
void ResetProjectionViewFlags(CProjectionInput &Input);

// Position of one button of the current view. The spectator LEAVE is the only
// button whose position depends on the view, so drawing, hit testing and the
// acceptance driver all share this function instead of repeating the rule.
void ButtonPosition(const CProjectionInput &Input, int Button, float *pX, float *pY);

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
	//
	// Their distance is set by the widest hand they can show. A full hand is 20
	// cards in two rows of ten at OPPONENT_STEP_X, so one group reaches
	// OPPONENT_GROUP_HALF_WIDTH = 140 units to each side of its seat. Two seats
	// 360 units apart therefore keep 80 units of clear felt between the groups,
	// while the outer edge stays at 320, inside the 330 unit half width of the
	// felt ellipse.
	static constexpr float OTHER_LEFT_X = -180.0f;
	static constexpr float OTHER_RIGHT_X = 180.0f;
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
	// A projected card is the full square of its 64 unit tee body, and the hit
	// area matches that square. A circle of radius 22 used to stand in for it,
	// which left the top and bottom strips of a card unclickable.
	//
	// The squares of neighbouring cards overlap, so the hit test walks the cards
	// in reverse draw order and takes the drawn top layer: the viewer selects the
	// card whose face they can see, not the one hidden underneath.
	static constexpr float HAND_HIT_HALF_WIDTH = 32.0f;
	static constexpr float HAND_HIT_HALF_HEIGHT = 32.0f;

	// Opponent card grid: two rows of ten, centred on the seat, using the same
	// 64 unit card body as the own hand. The step is narrower than the hand step
	// because the two opponents share the width above the table and a full hand
	// has to fit between its own seat and the middle of the felt.
	//
	// These are the only place the opponent fan is defined: the projection, the
	// bottom card flight target, the hit free layout checks and the map preview
	// all derive from them instead of repeating 10/24/34.
	static constexpr int OPPONENT_CARDS_PER_ROW = 10;
	static constexpr float OPPONENT_STEP_X = 24.0f;
	static constexpr float OPPONENT_ROW_STEP_Y = 34.0f;
	// First row sits just below the seat centre, so the fan hangs under the
	// avatar instead of covering it.
	static constexpr float OPPONENT_FIRST_ROW_Y = 40.0f;
	// Half width of one full fan, including the drawn body of its outer card.
	static constexpr float OPPONENT_GROUP_HALF_WIDTH =
		(OPPONENT_CARDS_PER_ROW - 1) * OPPONENT_STEP_X * 0.5f + HAND_HIT_HALF_WIDTH;
	// Lowest drawn edge of the second row, measured from the seat centre.
	static constexpr float OPPONENT_GROUP_BOTTOM =
		OPPONENT_FIRST_ROW_Y + OPPONENT_ROW_STEP_Y + HAND_HIT_HALF_HEIGHT;

	// Verification room. The eight candidates form a 4x2 block below the tee and
	// the four code cards a row above it, so the viewer reads the code and the
	// cards to click without either covering the local tee at screen centre.
	//
	// Candidate centres: x = -126, -42, 42, 126 and y = 116, 190. The first
	// row's top edge is 116 - 26 (selected) - 32 = 58, which clears the tee body
	// at 32; the second row's bottom edge is 190 + 32 = 222, and the far corner
	// sits at sqrt(126^2 + 222^2) = 255 units, inside the aiming radius.
	static constexpr int VERIFICATION_COLUMNS = 4;
	static constexpr float VERIFICATION_STEP_X = 84.0f;
	static constexpr float VERIFICATION_FIRST_X = -(VERIFICATION_COLUMNS - 1) * VERIFICATION_STEP_X * 0.5f;
	static constexpr float VERIFICATION_CANDIDATE_FIRST_Y = 116.0f;
	static constexpr float VERIFICATION_CANDIDATE_ROW_STEP_Y = 74.0f;
	// The code row: cards 62 apart, centred above the tee, clear of the tee body
	// at y = -112 + 32 = -80 < -32, and clear of the instruction above it.
	static constexpr float VERIFICATION_CODE_Y = -180.0f;
	static constexpr float VERIFICATION_CODE_STEP_X = 62.0f;
	// Instruction objects. The client draws a name plate above the tee body, so a
	// fully transparent tee reads as a floating line of text. The three sections
	// share the body line at VERIFICATION_PROMPT_Y and their names land about
	// cl_nameplates_offset (30) above it, directly over the code row instead of
	// covering it.
	static constexpr float VERIFICATION_PROMPT_Y = -230.0f;
	static constexpr float VERIFICATION_TEXT_STEP_X = 120.0f;
	// Status line: whether the previous answer was wrong. It sits beside CONFIRM,
	// clear of the candidate block (which ends at x = 158), and is read only.
	static constexpr float VERIFICATION_STATUS_X = 250.0f;
	static constexpr float VERIFICATION_STATUS_Y = 250.0f;
	// CONFIRM sits below the candidate block, on the vertical axis, where a click
	// is unambiguous: the nearest candidate centre is 100 units away and its hit
	// radius is 42, so the two regions cannot overlap.
	static constexpr float VERIFICATION_CONFIRM_X = 0.0f;
	static constexpr float VERIFICATION_CONFIRM_Y = 300.0f;
	static void VerificationCandidateOffset(int Index, bool Selected, float *pX, float *pY);
	static void VerificationCodeOffset(int Index, float *pX, float *pY);
	// Buttons sit above the first hand row. The gap to the nearest hand centre
	// (HAND_Y = 200) is 110 units. A button's lowest hit point is 90 + 42 = 132,
	// and the top edge of a selected card is 200 - 26 - 32 = 142, so the two
	// regions still cannot overlap.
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
	// The AI switch of an opponent hovers just above its avatar. The seat moved
	// out to 180 to separate the two fans, which would put a switch on the seat
	// axis at sqrt(180^2 + 316^2) = 363 units, past the default cursor distance.
	// The switch is therefore inset towards the table centre by 20 units: at
	// sqrt(160^2 + 316^2) = 354 units it stays clickable, and it still sits above
	// the avatar rather than on the card fan below it.
	static constexpr float SEAT_TOGGLE_OFFSET_Y = -56.0f;
	static constexpr float SEAT_TOGGLE_INSET_X = 20.0f;
	// Identity plate beside an opponent, on the outer side of its seat so it
	// never covers the avatar or its card backs. The plate is display only and is
	// never hit tested, so it may sit outside the cursor radius: at 180 + 110 it
	// stays clear of the fan (which ends at 320) without leaving the table.
	static constexpr float SEAT_LABEL_OFFSET_X = 110.0f;
	// The commit hint sits on the button line, far to the right. It is read only
	// and never hit tested, so it only has to stay inside the aiming radius and
	// out of the card faces: 313 units from the origin.
	static constexpr float HINT_X = 300.0f;
	static constexpr float HINT_Y = 90.0f;
	// The identity plate of the viewer's own seat: bottom left, on the height of
	// the commit hint on the opposite side. It is display only and is never hit
	// tested. The hand starts at y = 200 and its leftmost column at x = -162,
	// so the plate's nearest card square is about 158 units away and the plate
	// cannot cover a card. A spectator has no hand and no hint, so the same point
	// is free in that view as well.
	static constexpr float SELF_SEAT_LABEL_X = -300.0f;
	static constexpr float SELF_SEAT_LABEL_Y = 90.0f;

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
	static void SpectatorLeaveOffset(float *pX, float *pY);
	// One of the seven side positions of the spectator view. Index 6 is reserved
	// and never carries an object.
	static void SpectatorOffset(int Index, float *pX, float *pY);
	// Angle of one slot of that arc, in degrees, measured upwards from the
	// outward horizontal. Only the magnitude: the side decides the sign of x.
	// Returns 0 for an index outside the arc.
	static float SpectatorArcAngle(int Index);
	// Index inside a play of Count cards. Every play is centred on the table,
	// whatever seat played it, so only the count matters.
	static void TableCardOffset(int Index, int Count, float *pX, float *pY);
	// Opponent card backs use the same two row grid as the own hand, so twenty
	// backs stay a compact block instead of a line wider than the screen.
	static void OpponentBackOffset(int RelativeSeat, int Index, int Count, float *pX, float *pY);
	// Lobby AI switch above a seat of the thumbnail.
	static void SeatToggleOffset(int RelativeSeat, float *pX, float *pY);
	// Identity plate beside an opponent, on the outer side of its seat so it
	// never covers the avatar or its card backs.
	static void SeatLabelOffset(int RelativeSeat, float *pX, float *pY);
	// The table's own LEAVE button, clear of the hand and of the phase buttons.
	static constexpr float TABLE_LEAVE_X = 300.0f;
	static constexpr float TABLE_LEAVE_Y = 176.0f;
	// Auto/Resume button directly above the table LEAVE button in the same
	// right-hand column. It sits outside the shared table play row (y = -100)
	// and clear of the hand (y >= 200), the phase buttons, the hint line at
	// (300, 90) and the 360 unit aiming radius.
	static constexpr float DELEGATE_BUTTON_X = 300.0f;
	static constexpr float DELEGATE_BUTTON_Y = 0.0f;
	// The spectator LEAVE uses the lower right corner as well, so it can never
	// cover the centre seat's card backs. It is the same point as the table
	// LEAVE but a separate object and a separate input path.
	static constexpr float SPECTATOR_LEAVE_X = 300.0f;
	static constexpr float SPECTATOR_LEAVE_Y = 176.0f;
	// Outer arc of the spectator view. It is an ellipse around the table centre
	// rather than a circle, because the table is wider than it is tall, and the
	// arc has to clear the opponent card backs, the played card row and the
	// identity plates while staying inside the visible area of the client.
	//
	// The angle of a slot is measured upwards from the outward horizontal: slot 0
	// sits almost level with the table centre, slot 2 (and its mirror, slot 3) is
	// the highest position beside the opponent seat. A larger angle is a position
	// further up the arc, not further out.
	//
	// Index 0..2 are the left arc, index 3..5 the mirrored right arc, and index 6
	// closes the ellipse on the vertical axis. Slot 6 is reserved: it is part of
	// the geometry so a future slot has a rhythm to follow, but it is never
	// projected (see CVisualId::SPECTATOR_SLOTS).
	static constexpr float SPECTATOR_ARC_RX = 480.0f;
	static constexpr float SPECTATOR_ARC_RY = 330.0f;
	static constexpr float SPECTATOR_ARC_CENTER_Y = TABLE_CENTER_Y;
	// Smallest and largest allowed distance between two neighbouring slots of the
	// same side. Two projected tees are 64 units wide, so anything below 80 would
	// let their bodies touch; the upper bound is what still reads as one arc.
	static constexpr float SPECTATOR_MIN_GAP = 80.0f;
	static constexpr float SPECTATOR_MAX_GAP = 140.0f;
	// A watcher is display only and never hit tested, so it is not bound by the
	// 360 unit aiming radius. It is bound by the table instead: every slot has to
	// sit outside the ellipse of the wood, which is the "further away than the
	// table" the arc is drawn for.
	static constexpr float SPECTATOR_MIN_RADIUS = 360.0f;
	// Resource room grid. 16 columns keep the 80 language-specific entries on
	// five rows, and the block sits above the tee, which the client keeps on the
	// screen centre. The row step is 42 and the first row -340, so the lowest row
	// sits at y = -172: its body spans [-204, -140], clear of the tee at
	// [-32, 32], and the button row at BUTTON_Y is far below the grid, so
	// nothing covers a click.
	static constexpr int RESOURCE_COLUMNS = 16;
	static constexpr float RESOURCE_STEP_X = 50.0f;
	static constexpr float RESOURCE_STEP_Y = 42.0f;
	static constexpr float RESOURCE_FIRST_X = -(RESOURCE_COLUMNS - 1) * RESOURCE_STEP_X * 0.5f;
	static constexpr float RESOURCE_FIRST_Y = -340.0f;
	// The three hint lines are captions of the room button: their transparent
	// bodies share the button's row, so the name plates, which the client draws
	// about 30 units above the body, sit directly above LOAD instead of floating
	// in the band under the grid. The bodies are display only, and the room's
	// hit test still answers for the button alone. The middle line shares x = 0
	// with the button; the transparent skin makes it a caption, not a cover.
	static constexpr float RESOURCE_HINT_Y = BUTTON_Y;
	// 260 separates the three default-size name plates at -260, 0 and +260. The
	// earlier 140 step left the invisible tee bodies apart but still overlapped
	// their text, which is wider than one tee.
	static constexpr float RESOURCE_HINT_STEP_X = 260.0f;
	// Entry language selection room. Two countryball options sit on the screen
	// centre line, symmetric around the local tee so the viewer clicks left for
	// Chinese or right for English. Both are inside the 360 unit aiming radius
	// (distance 160), and the distance between them is 320, far beyond two
	// BUTTON_HIT_RADIUS (84), so a click is never ambiguous.
	static constexpr int LANGUAGE_OPTIONS = 2;
	static constexpr float LANGUAGE_OPTION_X = 160.0f;
	static constexpr float LANGUAGE_OPTION_Y = 0.0f;
	static void LanguageOptionOffset(int Index, float *pX, float *pY);
	static void ResourceSkinOffset(int Index, int Count, float *pX, float *pY);
	// Hover-triggered item wheel around a hovered opponent seat or spectator.
	// Egg (0) always sits above tomato (1); right-side targets mirror inward to
	// the left so neither option crosses an outer edge or overlaps a neighbor.
	static constexpr float ITEM_TARGET_HIT_RADIUS = 44.0f;
	static constexpr float ITEM_OPTION_HIT_RADIUS = 28.0f;
	static constexpr float ITEM_SEAT_WHEEL_RADIUS = 82.0f;
	static constexpr float ITEM_SEAT_WHEEL_HALF_ANGLE_DEG = 22.0f;
	static constexpr float ITEM_SPECTATOR_WHEEL_RADIUS = 84.0f;
	static constexpr float ITEM_SPECTATOR_WHEEL_HALF_ANGLE_DEG = 21.5f;
	static constexpr float ITEM_SPECTATOR_INWARD_Y = -40.0f;
	static void ItemWheelOptionOffset(bool IsSpectatorTarget, float TargetX, float TargetY, int OptionIndex, float *pX, float *pY);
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

// Entry language selection room option helpers: left (0) is the China ball
// labelled 中文 (ELanguage::ZH), right (1) is the USA ball labelled English
// (ELanguage::EN). Out of range indices return "" / ELanguage::EN.
const char *LanguageOptionSkin(int Index);
const char *LanguageOptionName(int Index);
ELanguage LanguageOptionValue(int Index);

// Builds the entry language selection room: two countryball options, left for
// Chinese and right for English. It reads no session state at all.
CProjection BuildLanguageProjection(const CProjectionInput &Input);

// Language selection hit test: returns 0 for the left (Chinese) option, 1 for
// the right (English) option, or -1 when the target hits neither.
int HitTestLanguageOption(const CProjectionInput &Input, float TargetX, float TargetY);

// Builds the lobby thumbnail: the three seats of the table as small avatars
// with their real identity and the lobby buttons. No card of any hand is read.
CProjection BuildLobbyProjection(const CProjectionInput &Input);

// Emoticon bubble routing captured from the last snapshot sent to one viewer.
// The client draws a bubble attached to the snapshot object that carries the
// target id, so when a speaker is projected under a reserved visual id (seat
// avatar, lobby avatar or spectator avatar) the bubble has to be addressed to
// that id rather than to the speaker's real client id (which the client either
// does not render or renders as an invisible local tee).
struct CEmoticonRoutes
{
	int m_SpectatorTick = -1;
	int m_aSpectatorSource[CVisualId::SPECTATORS_SHOWN] = {-1, -1, -1, -1, -1};
	int m_aSpectatorVisualId[CVisualId::SPECTATORS_SHOWN] = {-1, -1, -1, -1, -1};
	int m_SeatTick = -1;
	int m_aSeatSource[MAX_SEATS] = {-1, -1, -1, -1};
	int m_aSeatVisualId[MAX_SEATS] = {-1, -1, -1, -1};
	// Authoritative seat -> projected AVATAR / LOBBY_AVATAR visual id for any
	// seat (both human and pure-AI seats) so server-driven bot seats can also
	// emit bubble emoticons on every viewer's table or lobby snapshot.
	int m_SeatAvatarTick = -1;
	int m_aSeatAvatarVisualId[MAX_SEATS] = {-1, -1, -1, -1};
	void Clear();
};

enum class EEmoticonRouteAction : uint8_t
{
	// The receiver keeps the stock path: SendEmoticon(real client id).
	STOCK = 0,
	// Address the bubble to this visual id in the receiver's snapshot.
	PROJECTED,
	// Drop the bubble for this receiver: the speaker has no visible object and
	// the real id would land on an unrelated projected object.
	DROP,
};

struct CEmoticonRouteResult
{
	EEmoticonRouteAction m_Action = EEmoticonRouteAction::DROP;
	int m_VisualId = -1;
	bool m_Overflow = false;
};

// Records the visual ids that represent people in one viewer's projection:
// the listed watcher rows of the spectator view and the seat avatars of the
// table or lobby view. Called once per snapshot with the projection that was
// actually built for this viewer. pSeatClients is indexed by authoritative
// seat and holds the real client id of a human seat, or -1 for a bot seat.
void CaptureEmoticonRoutes(const CProjection &Projection, const CProjectionInput &Input, const int *pSeatClients, int SeatCount,
	int ServerTick, CEmoticonRoutes *pOut);

// Resolves the projected AVATAR / LOBBY_AVATAR visual id for any seat (human
// or bot) in a viewer's last snapshot, or -1 when that viewer does not see
// seats or has no captured avatar for Seat.
int ResolveSeatEmoticonVisualId(int Seat, bool ReceiverSeesSeats, const CEmoticonRoutes &Routes);

// Decides how one sender's emoticon reaches one receiver, given the sender's
// and receiver's flows and whether the receiver snaps the sender's real
// character (a player object alone draws no tee).
//
// A spectator is checked before the receiver == sender echo: a spectator's own
// real tee is hidden behind an invisible transparent skin at the table centre,
// while their visible existence for every table viewer (including themselves)
// is the SPECTATOR_AVATAR on the outer arc.
CEmoticonRouteResult ResolveEmoticonRoute(int SenderClientId, bool SenderIsSpectator, bool SenderIsSeated, int ReceiverClientId,
	bool ReceiverSeesSpectators, bool ReceiverSeesSeats, bool ReceiverSnapsRealSender, const CEmoticonRoutes &Routes);

// Builds the verification room: the four cards of the code, the eight
// candidates with the selected ones lifted, the instruction lines and the
// CONFIRM button. It reads one client's challenge and no session state at all.
CProjection BuildVerificationProjection(const CProjectionInput &Input);

// Verification candidate hit test. The full card square is the target, the
// visible top layer wins, and a selected card is tested where it is drawn
// (lifted). Returns the candidate index or -1.
int HitTestVerificationCandidate(const CProjectionInput &Input, float TargetX, float TargetY);

// Direction vector that makes a projected tee look at the given relative seat.
void LookDirection(int FromRelativeSeat, int ToRelativeSeat, float *pTargetX, float *pTargetY);

// Maps one continuous table point from SourceViewerSeat's relative frame to
// DestViewerSeat's relative frame using the seat triangle barycentric transform.
// Points inside the triangle, on edges, and outside the table all map
// continuously and compatibly across viewers.
void MapTablePoint(float SourceX, float SourceY, int SourceViewerSeat, int DestViewerSeat, int SeatCount,
	float *pOutX, float *pOutY);

// Direction vector from seat Seat's projected avatar to the continuous table
// point (SourceX, SourceY) expressed in Seat's own relative frame.
void SeatLookDirection(int Seat, float SourceX, float SourceY, int ViewerSeat, int SeatCount,
	float *pTargetX, float *pTargetY);

// Direction vector from spectator arc position Slot to the continuous canonical
// table point (SourceX, SourceY) mapped into ViewerSeat's relative frame.
void SpectatorLookPointDirection(int Slot, float SourceX, float SourceY, int ViewerSeat, int SeatCount,
	float *pTargetX, float *pTargetY);

// Appends the watcher row of the table views: up to five real watchers on the
// outer arc plus the overflow indicator. Both a seated viewer and the spectator
// view call it, so the two views list the same watchers at the same positions.
void AppendSpectators(CProjection &Projection, const CProjectionInput &Input, int ViewerSeat, int SeatCount);

// CHARACTERFLAG_* bits for projected tees: collision and weapon/hook hits are
// disabled so the DDNet client's prediction never collides with UI objects,
// while CHARACTERFLAG_SOLO and CHARACTERFLAG_MOVEMENTS_DISABLED stay off so
// cards and buttons keep their normal opaque appearance.
int ProjectedCharacterFlags();

// Authoritative seat a watcher's cursor singles out, or -1 when it does not name
// one (aimed between two seats, or at the table as a whole). The decision is taken
// at the table anchor, which is where a watcher's cursor is anchored; the arc slot
// the avatar is drawn at is too far to the side to tell the two opponents apart.
int ResolveSpectatorLookSeat(float TargetX, float TargetY, int SeatCount);

// Direction vector that makes the watcher drawn at `Slot` look at `LookSeat` as
// this viewer sees it. The gaze leaves the avatar's own arc slot and lands on the
// seat's projected position, so "watches A" reads as "watches A" from every seat.
void SpectatorLookDirection(int Slot, int LookSeat, int ViewerSeat, int SeatCount, float *pTargetX, float *pTargetY);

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
// Table LEAVE hit test. Returns true when the target is on the independent
// leave button of a seated viewer.
bool HitTestTableLeave(const CProjectionInput &Input, float TargetX, float TargetY);
// Delegate button hit test. Enabled only for a seated human viewer.
bool HitTestDelegateButton(const CProjectionInput &Input, float TargetX, float TargetY);
// Spectator LEAVE hit test. It is deliberately not part of the central button
// row: the centre seat of a spectator view owns that space.
bool HitTestSpectatorLeave(const CProjectionInput &Input, float TargetX, float TargetY);
// Item wheel option hit test. Returns 0 for egg, 1 for tomato, or -1 when the
// cursor does not fall on either option of the hovered target's wheel.
int HitTestItemWheelOption(bool IsSpectatorTarget, float TargetX, float TargetY, float CursorX, float CursorY);

// Display identity of the seat the server drives at the given level. The
// legacy overload without a level is kept for callers that only need a valid
// neutral identity.
const char *BotIdentityName(EBotLevel Level);
CVisualIdentity ServerDrivenIdentity(int Seat, EBotLevel Level);
CVisualIdentity ServerDrivenIdentity(int Seat);

// A viewer's own tee is hidden while that viewer spectates the table: the body
// would stand on the cards and the table centre. The stock client draws the
// local tee from the client info of its own player object, so the only place
// the controller can change it is that snapshot. Returns the skin to send for
// the local player of one viewer; every other object keeps its own skin.
// Official DDNet robot skin mirrored under docs/public/skins/Robot.png and
// docs/public/skins/community/Robot.png. Exact case matters on case-sensitive
// skin hosts.
constexpr const char *DELEGATED_PLAYER_SKIN = "Robot";

// Overrides a valid human seat identity's skin to DELEGATED_PLAYER_SKIN and
// clears custom color while preserving name, clan and country. No-op when
// Delegated is false or Identity is invalid.
void ApplyDelegatedSkinOverride(CVisualIdentity &Identity, bool Delegated);

const char *LocalProjectionSkin(bool IsOwnSpectator, const char *pOriginal);
const char *LocalProjectionSkin(bool IsOwnSpectator, bool IsDelegatedSeat, const char *pOriginal);

} // namespace doudizhu

#endif // GAME_SERVER_DOUDIZHU_PRESENTATION_H
