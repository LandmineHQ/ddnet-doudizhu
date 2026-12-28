#include "presentation.h"

#include "points.h"

#include <base/log.h>
#include <base/str.h>
#include <base/vmath.h>

// EMOTE_NORMAL: a projected tee needs a neutral eye state, and the constant lives
// in the generated protocol header, which the presentation layer does not get
// through its own headers.
#include <generated/protocol.h>

#include <algorithm>
#include <cmath>
#include <iterator>

namespace doudizhu
{
namespace
{
// Upper bound for the projected object count. Avatars plus every fixed slot.
constexpr int MAX_VISUAL_TEES = MAX_SEATS + CVisualId::COUNT;

// Ticks a played card needs to travel from its owner to the table. The client
// interpolates between two snapshots that carry the same id, so the card slides
// instead of jumping as long as the id stays the same.
constexpr float PLAY_ANIM_TICKS = 12.0f;

// Dealing animation timing, in session ticks from the start of DEALING. The
// shuffle happens first, then the cards are handed out one after another.
constexpr int DEAL_SHUFFLE_TICKS = 25;
constexpr float DEAL_CARD_STEP = 2.0f;
constexpr float DEAL_CARD_FLIGHT = 10.0f;
// Number of backs that take part in the shuffle: enough to read as a shuffling
// pile, few enough that it stays compact on the table.
constexpr int DEAL_SHUFFLE_CARDS = 5;

// Ticks the three bottom cards take to travel from the table centre into the
// landlord's hand once the landlord is known. The cards are public from that
// moment, so the faces are read only after it.
constexpr float BOTTOM_CARD_REVEAL_TICKS = static_cast<float>(BOTTOM_CARD_FLIGHT_TICKS);

// Where a flying bottom card lands: on the owner's card row, so the card joins
// the backs instead of stopping on the avatar body. A seated viewer reads its
// own hand as faces below the tee, so its own row is the hand row; every other
// case, including a spectator that sees every seat as a fan, lands on the first
// back of the seat.
void BottomCardTarget(int RelativeSeat, bool ViewerHoldsSeat, float *pX, float *pY)
{
	if(ViewerHoldsSeat && RelativeSeat == 0)
	{
		*pX = CLayout::OWN_X;
		*pY = CLayout::HAND_Y;
		return;
	}
	CLayout::OpponentBackOffset(RelativeSeat, 0, 1, pX, pY);
}

void SetName(CVisualTee &Tee, const char *pName)
{
	// A name that will not be sent must not be stored either: the dump and the
	// hit tests then agree with the snapshot on what the object carries.
	if(!RoleShowsName(Tee.m_Role))
	{
		Tee.m_aName[0] = '\0';
		return;
	}
	str_copy(Tee.m_aName, pName != nullptr ? pName : "", sizeof(Tee.m_aName));
}

void ClearName(CVisualTee &Tee)
{
	Tee.m_aName[0] = '\0';
}

// Short seat identity. Chinese fits the 15 byte name field, so the plate of a
// Chinese viewer can name the role in their language; the English form stays
// the international one used by every other viewer.
const char *SeatRoleLabel(const CTableSession &Session, int Seat, ELanguage Language)
{
	if(Seat < 0 || Seat >= Session.SeatCount())
		return "";
	return Text(Language, Session.Seat(Seat).m_IsLandlord ? "LANDLORD" : "FARMER",
		Session.Seat(Seat).m_IsLandlord ? "地主" : "农民");
}

void ApplyIdentity(CVisualTee &Tee, const CVisualIdentity &Identity)
{
	if(!Identity.m_Valid)
		return;
	str_copy(Tee.m_aName, Identity.m_aName, sizeof(Tee.m_aName));
	str_copy(Tee.m_aClan, Identity.m_aClan, sizeof(Tee.m_aClan));
	Tee.m_Country = Identity.m_Country;
	str_copy(Tee.m_aSkin, Identity.m_aSkin, sizeof(Tee.m_aSkin));
	Tee.m_UseCustomColor = Identity.m_UseCustomColor;
	Tee.m_ColorBody = Identity.m_ColorBody;
	Tee.m_ColorFeet = Identity.m_ColorFeet;
}

void SetSkin(CVisualTee &Tee, const char *pSkin)
{
	str_copy(Tee.m_aSkin, pSkin, sizeof(Tee.m_aSkin));
}

float Clamp01(float Value)
{
	return std::clamp(Value, 0.0f, 1.0f);
}

// Position of a card that is being dealt. Before the shuffle ends the card is
// part of a small pile that circles the table centre; afterwards it flies from
// the centre to its final slot. Returns false while the card is still in the
// deck, which keeps it out of the snapshot entirely.
bool DealCardPosition(int Index, int ElapsedTicks, float FinalX, float FinalY, float *pX, float *pY)
{
	if(ElapsedTicks < DEAL_SHUFFLE_TICKS)
	{
		if(Index >= DEAL_SHUFFLE_CARDS)
			return false;
		const float Phase = static_cast<float>(ElapsedTicks) * 0.35f + static_cast<float>(Index) * 1.1f;
		*pX = CLayout::DEAL_ORIGIN_X + std::cos(Phase) * 26.0f;
		*pY = CLayout::DEAL_ORIGIN_Y + std::sin(Phase * 1.3f) * 14.0f;
		return true;
	}

	const float Start = static_cast<float>(DEAL_SHUFFLE_TICKS) + static_cast<float>(Index) * DEAL_CARD_STEP;
	if(static_cast<float>(ElapsedTicks) < Start)
		return false;
	const float Progress = Clamp01((static_cast<float>(ElapsedTicks) - Start) / DEAL_CARD_FLIGHT);
	*pX = CLayout::DEAL_ORIGIN_X + (FinalX - CLayout::DEAL_ORIGIN_X) * Progress;
	*pY = CLayout::DEAL_ORIGIN_Y + (FinalY - CLayout::DEAL_ORIGIN_Y) * Progress;
	return true;
}

// True while the session is handing out cards. The projection hides every card
// identity in that window: a viewer must not read another hand during the
// animation, and must not read its own before the last card has arrived.
bool IsDealing(const CTableSession &Session)
{
	return Session.State() == ESessionState::DEALING;
}

// Resource entries fly in from the pile in the middle of the room. The entry
// becomes visible at its own tick and settles after RESOURCE_ENTRY_FLIGHT_TICKS,
// so a viewer reads the list filling up rather than appearing at once.
bool ResourceEntryPosition(int Index, int Elapsed, float FinalX, float FinalY, float *pX, float *pY)
{
	const float Start = static_cast<float>(Index * RESOURCE_REVEAL_STEP_TICKS);
	const float Progress = Clamp01((static_cast<float>(Elapsed) - Start) / static_cast<float>(RESOURCE_ENTRY_FLIGHT_TICKS));
	// The pile sits on the table line, clear of the grid and of the tee body.
	*pX = static_cast<float>(CLayout::DEAL_ORIGIN_X) + (FinalX - static_cast<float>(CLayout::DEAL_ORIGIN_X)) * Progress;
	*pY = static_cast<float>(CLayout::DEAL_ORIGIN_Y) + (FinalY - static_cast<float>(CLayout::DEAL_ORIGIN_Y)) * Progress;
	return true;
}

void AppendButton(CProjection &Projection, const CProjectionInput &Input, int Button, int Slot, const char *pLabel, float X, float Y)
{
	if(Slot < 0 || Slot >= CVisualId::COUNT)
		return;
	if(static_cast<int>(Projection.m_Tees.size()) >= MAX_VISUAL_TEES)
		return;
	CVisualTee Tee;
	Tee.m_Id = Input.m_aVisualId[Slot];
	if(Tee.m_Id < 0)
		return;
	Tee.m_Slot = Slot;
	Tee.m_Role = EVisualRole::BUTTON;
	Tee.m_Seat = -1;
	Tee.m_RelativeSeat = -1;
	Tee.m_CardIndex = Button;
	Tee.m_X = X;
	Tee.m_Y = Y;
	// The label is carried by the skin: the button is not a person, so it has
	// no name, and the skin is the only way to keep it readable.
	SetName(Tee, pLabel);
	char aSkin[MAX_SKIN_LENGTH];
	FormatButtonSkinName(Input.m_Language, pLabel, aSkin, sizeof(aSkin));
	SetSkin(Tee, aSkin);
	Tee.m_Score = Button + 1;
	Projection.m_Tees.push_back(Tee);
}

// One read only text line. It is a fully transparent tee, so only the name plate
// is drawn; no hit test ever returns it. The verification room and the resource
// room both use it, so the two views cannot drift apart in how a line is built.
void AppendTransparentText(CProjection &Projection, const CProjectionInput &Input, int Slot, const char *pText, float X,
	float Y, int Score)
{
	if(Slot < 0 || Slot >= CVisualId::COUNT)
		return;
	if(pText == nullptr || pText[0] == '\0')
		return;
	if(static_cast<int>(Projection.m_Tees.size()) >= MAX_VISUAL_TEES)
		return;
	const int Id = Input.m_aVisualId[Slot];
	if(Id < 0)
		return;
	CVisualTee Tee;
	Tee.m_Id = Id;
	Tee.m_Slot = Slot;
	Tee.m_Role = EVisualRole::HINT;
	Tee.m_Seat = -1;
	Tee.m_RelativeSeat = -1;
	Tee.m_CardIndex = -1;
	Tee.m_X = X;
	Tee.m_Y = Y;
	// Straight down: the text is read from the body position, and a slanted
	// gaze would only make the eyes of an invisible tee meaningless.
	Tee.m_TargetX = 0.0f;
	Tee.m_TargetY = 1.0f;
	SetName(Tee, pText);
	SetSkin(Tee, "ddz1_transparent");
	// A body would hide the room behind the text; the transparent skin is the
	// only reason the line reads as floating text.
	Tee.m_UseCustomColor = 0;
	Tee.m_Country = -1;
	Tee.m_Score = Score;
	Projection.m_Tees.push_back(Tee);
}

} // namespace

const char *VisualRoleName(EVisualRole Role)
{
	switch(Role)
	{
	case EVisualRole::AVATAR: return "avatar";
	case EVisualRole::CARD_FACE: return "card-face";
	case EVisualRole::CARD_BACK: return "card-back";
	case EVisualRole::PLAYED_CARD: return "played-card";
	case EVisualRole::BUTTON: return "button";
	case EVisualRole::RESOURCE_SKIN: return "resource-skin";
	case EVisualRole::HINT: return "hint";
	case EVisualRole::CHAT_HEAD: return "chat-head";
	case EVisualRole::LOBBY_AVATAR: return "lobby-avatar";
	case EVisualRole::BOTTOM_CARD: return "bottom-card";
	case EVisualRole::SEAT_LABEL: return "seat-label";
	case EVisualRole::SPECTATOR_AVATAR: return "spectator-avatar";
	case EVisualRole::CODE_CARD: return "code-card";
	case EVisualRole::LANGUAGE_OPTION: return "language-option";
	case EVisualRole::ITEM_OPTION: return "item-option";
	default: return "unknown";
	}
}

bool RoleShowsName(EVisualRole Role)
{
	switch(Role)
	{
	case EVisualRole::AVATAR:
	case EVisualRole::LOBBY_AVATAR:
	case EVisualRole::CHAT_HEAD:
	case EVisualRole::SEAT_LABEL:
	case EVisualRole::SPECTATOR_AVATAR:
	case EVisualRole::LANGUAGE_OPTION:
		return true;
	case EVisualRole::HINT:
		// The hint is the one non person object with a readable name: it is the
		// text that tells the viewer which key commits a selection.
		return true;
	default:
		return false;
	}
}

bool IsSystemWhisperTeam(int Team)
{
	// TEAM_WHISPER_RECV is the value the stock client renders as a received
	// private message. The controller uses it for the server authored lines, and
	// only those lines are exempt from the DND and whisper preferences of the
	// receiver: they are guidance of this game type, not chat between players.
	return Team == TEAM_WHISPER_RECV;
}

CVisualIdentity SystemAuthorIdentity(ELanguage Language)
{
	CVisualIdentity Identity;
	Identity.m_Valid = true;
	str_copy(Identity.m_aName, Text(Language, "system", "系统"));
	str_copy(Identity.m_aSkin, "default");
	Identity.m_Country = -1;
	return Identity;
}

// True when OtherClientId is among the MaxPeers lowest eligible ids of the room,
// not counting ViewerClientId itself. SnapCharacter forwards the real character
// of exactly those peers, so every viewer of a room sees the same visible subset.
bool IsRoomPeerVisible(const bool *pEligible, int ViewerClientId, int OtherClientId, int MaxPeers)
{
	if(pEligible == nullptr || MaxPeers <= 0)
		return false;
	if(ViewerClientId < 0 || ViewerClientId >= MAX_CLIENTS)
		return false;
	if(OtherClientId < 0 || OtherClientId >= MAX_CLIENTS || OtherClientId == ViewerClientId)
		return false;
	if(!pEligible[OtherClientId])
		return false;
	// The lowest ids win, so the same viewer always sees the same peers while the
	// room fills up and the last arrival is the one that stays hidden.
	int Preceding = 0;
	for(int Client = 0; Client < OtherClientId; Client++)
	{
		if(Client == ViewerClientId || !pEligible[Client])
			continue;
		Preceding++;
		if(Preceding >= MaxPeers)
			return false;
	}
	return true;
}

void BuildAllowedVisualSlots(EVisualView View, int ViewerSeat, int SeatCount, bool *pAllowed)
{
	if(pAllowed == nullptr)
		return;
	for(int Slot = 0; Slot < CVisualId::COUNT; Slot++)
		pAllowed[Slot] = false;
	if(SeatCount < 0)
		SeatCount = 0;
	if(SeatCount > TABLE_SEATS)
		SeatCount = TABLE_SEATS;
	const auto AllowChatHeads = [pAllowed]() {
		for(int Head = 0; Head < CVisualId::CHAT_HEADS; Head++)
			pAllowed[CVisualId::ChatHead(Head)] = true;
	};
	switch(View)
	{
	case EVisualView::SEATED:
		for(int Index = 0; Index < CVisualId::OWN_CARDS; Index++)
			pAllowed[CVisualId::OwnCard(Index)] = true;
		for(int Index = 0; Index < CVisualId::PLAYED_CARDS; Index++)
			pAllowed[CVisualId::PlayedCard(Index)] = true;
		for(int Button = 0; Button < CVisualId::BUTTONS; Button++)
			pAllowed[CVisualId::Button(Button)] = true;
		pAllowed[CVisualId::Hint()] = true;
		for(int Index = 0; Index < CVisualId::BOTTOM_CARDS; Index++)
			pAllowed[CVisualId::BottomCard(Index)] = true;
		for(int Relative = 1; Relative <= CVisualId::SEAT_LABELS; Relative++)
			pAllowed[CVisualId::SeatLabel(Relative)] = true;
		pAllowed[CVisualId::SelfSeatLabel()] = true;
		pAllowed[CVisualId::TableLeave()] = true;
		// The viewer's own seat avatar is the real player object, so only the
		// opponent avatars need a projected slot. Without a valid viewer seat
		// every avatar is projected, matching the public table fallback.
		for(int Seat = 0; Seat < SeatCount; Seat++)
		{
			if(ViewerSeat < 0 || ViewerSeat >= TABLE_SEATS || Seat != ViewerSeat)
				pAllowed[CVisualId::Avatar(Seat)] = true;
		}
		AllowChatHeads();
		for(int Index = 0; Index < CVisualId::SPECTATOR_SLOTS; Index++)
			pAllowed[CVisualId::Spectator(Index)] = true;
		pAllowed[CVisualId::DelegateButton()] = true;
		pAllowed[CVisualId::ItemWheelOption(0)] = true;
		pAllowed[CVisualId::ItemWheelOption(1)] = true;
		for(int Relative = ViewerSeat >= 0 && ViewerSeat < TABLE_SEATS ? 1 : 0; Relative < SeatCount; Relative++)
		{
			for(int Index = 0; Index < MAX_OPPONENT_BACKS; Index++)
				pAllowed[CVisualId::OpponentBack(Relative, Index)] = true;
		}
		break;
	case EVisualView::SPECTATOR:
		for(int Index = 0; Index < CVisualId::PLAYED_CARDS; Index++)
			pAllowed[CVisualId::PlayedCard(Index)] = true;
		pAllowed[CVisualId::SpectatorLeaveButton()] = true;
		for(int Index = 0; Index < CVisualId::BOTTOM_CARDS; Index++)
			pAllowed[CVisualId::BottomCard(Index)] = true;
		for(int Relative = 1; Relative <= CVisualId::SEAT_LABELS; Relative++)
			pAllowed[CVisualId::SeatLabel(Relative)] = true;
		pAllowed[CVisualId::SelfSeatLabel()] = true;
		for(int Seat = 0; Seat < SeatCount; Seat++)
			pAllowed[CVisualId::Avatar(Seat)] = true;
		AllowChatHeads();
		for(int Index = 0; Index < CVisualId::SPECTATOR_SLOTS; Index++)
			pAllowed[CVisualId::Spectator(Index)] = true;
		pAllowed[CVisualId::ItemWheelOption(0)] = true;
		pAllowed[CVisualId::ItemWheelOption(1)] = true;
		for(int Relative = 0; Relative < SeatCount; Relative++)
		{
			for(int Index = 0; Index < MAX_OPPONENT_BACKS; Index++)
				pAllowed[CVisualId::OpponentBack(Relative, Index)] = true;
		}
		break;
	case EVisualView::LOBBY:
		for(int Seat = 0; Seat < SeatCount; Seat++)
			pAllowed[CVisualId::Avatar(Seat)] = true;
		pAllowed[CVisualId::LobbyJoinButton()] = true;
		pAllowed[CVisualId::LobbySpectateButton()] = true;
		for(int Relative = 1; Relative <= SeatCount; Relative++)
			pAllowed[CVisualId::SeatToggle(Relative)] = true;
		AllowChatHeads();
		break;
	case EVisualView::RESOURCE:
		for(int Index = 0; Index < CVisualId::RESOURCE_ENTRIES; Index++)
		{
			const int Slot = CVisualId::ResourceSlot(Index);
			if(Slot >= 0 && Slot < CVisualId::COUNT)
				pAllowed[Slot] = true;
		}
		for(int Hint = 0; Hint < CVisualId::RESOURCE_HINTS; Hint++)
			pAllowed[CVisualId::ResourceHint(Hint)] = true;
		pAllowed[CVisualId::ResourceLoadButton()] = true;
		AllowChatHeads();
		break;
	case EVisualView::VERIFICATION:
		for(int Index = 0; Index < VERIFICATION_CANDIDATE_COUNT; Index++)
			pAllowed[CVisualId::VerificationCandidate(Index)] = true;
		for(int Index = 0; Index < VERIFICATION_CODE_LENGTH; Index++)
			pAllowed[CVisualId::VerificationCodeCard(Index)] = true;
		pAllowed[CVisualId::VerificationConfirm()] = true;
		pAllowed[CVisualId::VerificationPrompt()] = true;
		pAllowed[CVisualId::VerificationStatus(0)] = true;
		pAllowed[CVisualId::VerificationStatus(1)] = true;
		pAllowed[CVisualId::VerificationObjective()] = true;
		AllowChatHeads();
		break;
	case EVisualView::LANGUAGE:
		for(int Index = 0; Index < CVisualId::LANGUAGE_OPTIONS; Index++)
			pAllowed[CVisualId::LanguageOption(Index)] = true;
		AllowChatHeads();
		break;
	}
}

void BuildVisualIdMapForSlots(const bool *pReserved, const bool *pAllowed, int ViewerClientId, int *pOutMap, bool PeopleBehindCards)
{
	if(pOutMap == nullptr)
		return;
	// Partition allowed slots into two allocation-priority tiers while keeping
	// slot order strictly ascending within each tier:
	//   - Head: interactive cards, played cards, buttons, hint, bottom cards,
	//     labels, leave, toggles, avatars, chat heads, spectators, plus the
	//     seated delegate button when it borrows OpponentBack(0, 0) alone.
	//   - Tail: opponent card backs (and the borrowed resource grid tail).
	//
	// Selection keeps Head ahead of Tail so crowding only drops tail backs.
	// Because the stock client draws tees in ascending client id order, kept
	// slots are then anchored to the top of the free id pool in draw order:
	//   - PeopleBehindCards == true: People (Avatar/Spectator) < Tail < UI head
	//   - PeopleBehindCards == false: Tail < Head
	// Anchoring UI head slots at the very top keeps cards, buttons and chat
	// heads on stable snapshot ids when low-id players join or leave, while
	// keeping opponent avatars and spectators behind overlapping cards.
	const bool StandaloneDelegate =
		pAllowed != nullptr &&
		pAllowed[CVisualId::DelegateButton()] &&
		!pAllowed[CVisualId::OpponentBack(0, 1)];

	int aHeadSlots[CVisualId::COUNT];
	int HeadCount = 0;
	int aTailSlots[CVisualId::COUNT];
	int TailCount = 0;
	for(int Slot = 0; Slot < CVisualId::COUNT; Slot++)
	{
		pOutMap[Slot] = -1;
		if(pAllowed != nullptr && !pAllowed[Slot])
			continue;
		const bool IsHead = Slot < CVisualId::OpponentBack(0, 0) ||
			(StandaloneDelegate && Slot == CVisualId::DelegateButton());
		if(IsHead)
			aHeadSlots[HeadCount++] = Slot;
		else
			aTailSlots[TailCount++] = Slot;
	}

	int aFreeIds[MAX_CLIENTS];
	int FreeCount = 0;
	for(int Id = 0; Id < MAX_CLIENTS; Id++)
	{
		if(Id == ViewerClientId || (pReserved != nullptr && pReserved[Id]))
			continue;
		aFreeIds[FreeCount++] = Id;
	}

	const int HeadAssigned = std::min(HeadCount, FreeCount);
	const int TailAssigned = std::min(TailCount, FreeCount - HeadAssigned);

	const auto IsPeopleSlot = [](int Slot) {
		return (Slot >= CVisualId::Avatar(0) && Slot < CVisualId::Avatar(CVisualId::AVATARS)) ||
			(Slot >= CVisualId::Spectator(0) && Slot < CVisualId::Spectator(CVisualId::SPECTATOR_SLOTS));
	};

	int aPeopleSlots[CVisualId::COUNT];
	int PeopleCount = 0;
	int aUiSlots[CVisualId::COUNT];
	int UiCount = 0;
	for(int Index = 0; Index < HeadAssigned; Index++)
	{
		const int Slot = aHeadSlots[Index];
		if(PeopleBehindCards && IsPeopleSlot(Slot))
			aPeopleSlots[PeopleCount++] = Slot;
		else
			aUiSlots[UiCount++] = Slot;
	}

	const int TotalAssigned = PeopleCount + TailAssigned + UiCount;
	const int Start = FreeCount - TotalAssigned;
	for(int Index = 0; Index < PeopleCount; Index++)
		pOutMap[aPeopleSlots[Index]] = aFreeIds[Start + Index];
	for(int Index = 0; Index < TailAssigned; Index++)
		pOutMap[aTailSlots[Index]] = aFreeIds[Start + PeopleCount + Index];
	for(int Index = 0; Index < UiCount; Index++)
		pOutMap[aUiSlots[Index]] = aFreeIds[Start + PeopleCount + TailAssigned + Index];
}

void BuildVisualIdMap(const bool *pReserved, int ViewerClientId, int *pOutMap)
{
	BuildVisualIdMapForSlots(pReserved, nullptr, ViewerClientId, pOutMap, true);
}

int RelativeSeat(int Seat, int ViewerSeat, int SeatCount)
{
	if(Seat < 0 || SeatCount <= 0)
		return -1;
	if(ViewerSeat < 0)
		return Seat;
	return ((Seat - ViewerSeat) % SeatCount + SeatCount) % SeatCount;
}

void CLayout::SeatOffset(int RelativeSeat, float *pX, float *pY)
{
	switch(RelativeSeat)
	{
	case 0:
		*pX = OWN_X;
		*pY = OWN_Y;
		break;
	case 1:
		// The next seat clockwise appears on the right.
		*pX = OTHER_RIGHT_X;
		*pY = OTHER_Y;
		break;
	case 2:
		*pX = OTHER_LEFT_X;
		*pY = OTHER_Y;
		break;
	default:
		*pX = 0.0f;
		*pY = 0.0f;
		break;
	}
}

void CLayout::LobbySeatOffset(int Seat, float *pX, float *pY)
{
	// Three seats around the thumbnail: left and right in front of the viewer,
	// the third on the far side of the table, so the small table reads as a
	// table rather than as a row of heads.
	switch(Seat)
	{
	case 0:
		*pX = -LOBBY_SEAT_X;
		*pY = LOBBY_SEAT_Y;
		break;
	case 1:
		*pX = LOBBY_SEAT_X;
		*pY = LOBBY_SEAT_Y;
		break;
	default:
		*pX = 0.0f;
		*pY = LOBBY_SEAT_MIDDLE_Y;
		break;
	}
}

void CLayout::LobbySeatToggleOffset(int Seat, float *pX, float *pY)
{
	float SeatX = 0.0f, SeatY = 0.0f;
	LobbySeatOffset(Seat, &SeatX, &SeatY);
	*pX = SeatX;
	*pY = SeatY + SEAT_TOGGLE_OFFSET_Y;
}

void CLayout::HandCardOffset(int Index, bool Selected, float *pX, float *pY)
{
	// Two rows of ten, top row first, both centered on the table axis.
	const int Row = Index / HAND_CARDS_PER_ROW;
	const int Col = Index % HAND_CARDS_PER_ROW;
	*pX = HAND_FIRST_X + HAND_STEP_X * static_cast<float>(Col);
	*pY = HAND_Y + HAND_ROW_STEP_Y * static_cast<float>(Row) - (Selected ? HAND_SELECTED_LIFT : 0.0f);
}

void CLayout::VerificationCandidateOffset(int Index, bool Selected, float *pX, float *pY)
{
	// Four columns, two rows, both centred on the vertical axis. A selected card
	// is lifted by the same amount a selected hand card is, so the two
	// selections read the same way.
	const int Row = Index / VERIFICATION_COLUMNS;
	const int Col = Index % VERIFICATION_COLUMNS;
	*pX = VERIFICATION_FIRST_X + VERIFICATION_STEP_X * static_cast<float>(Col);
	*pY = VERIFICATION_CANDIDATE_FIRST_Y + VERIFICATION_CANDIDATE_ROW_STEP_Y * static_cast<float>(Row) -
		(Selected ? HAND_SELECTED_LIFT : 0.0f);
}

void CLayout::VerificationCodeOffset(int Index, float *pX, float *pY)
{
	// One row of four, centred like the candidate block, so the code reads as the
	// answer to the cards below it.
	const float StartX = -VERIFICATION_CODE_STEP_X * static_cast<float>(VERIFICATION_CODE_LENGTH - 1) * 0.5f;
	*pX = StartX + VERIFICATION_CODE_STEP_X * static_cast<float>(Index);
	*pY = VERIFICATION_CODE_Y;
}

void CLayout::ButtonOffset(int Button, float *pX, float *pY)
{
	// Buttons are centered around the viewer, so a single slot sits on the
	// vertical axis and two slots straddle it.
	const float Center = (3.0f - 1.0f) * 0.5f;
	*pX = (static_cast<float>(Button) - Center) * BUTTON_SPACING;
	*pY = BUTTON_Y;
}

void CLayout::SpectatorLeaveOffset(float *pX, float *pY)
{
	// The spectator sees every seat as a fan of backs, including the centre
	// seat, so the central button row is not free for it. The lower right
	// corner is clear of the hand rows, the phase buttons and the hint.
	*pX = SPECTATOR_LEAVE_X;
	*pY = SPECTATOR_LEAVE_Y;
}

float CLayout::SpectatorArcAngle(int Index)
{
	// Degrees, measured upwards from the outward horizontal. The three slots of
	// one side spread over 34 degrees, which puts them 100 and 110 units apart on
	// the ellipse while keeping every slot further from the table centre than the
	// wood of the table is. Slot 6 closes the arc on the axis.
	static constexpr float s_aAngle[CVisualId::SPECTATOR_POSITIONS] = {4.0f, 21.0f, 38.0f, 38.0f, 21.0f, 4.0f, 0.0f};
	if(Index < 0 || Index >= CVisualId::SPECTATOR_POSITIONS)
		return 0.0f;
	return s_aAngle[Index];
}

void CLayout::SpectatorOffset(int Index, float *pX, float *pY)
{
	// An outer arc around the table rather than two straight columns: the
	// watchers stand behind the seats, at a distance the table cannot reach. The
	// slot's angle is measured upwards from the outward horizontal, so a larger
	// angle is a position further up the arc; slot 2 and its mirror slot 3 are the
	// highest points, level with the opponent seats.
	//
	// The ellipse is wider than it is tall because the table is, and the arc has
	// to stay clear of the opponent card backs (|x| <= 320, y in [-220, -154]), of
	// the played card row (y = -100, |x| <= 323) and of the identity plates at
	// |x| = 290. Every real slot satisfies |x| > 378 and sits at least 456 units
	// from the table centre, so none of those overlaps is possible.
	//
	// The sixth slot is the overflow indicator and the seventh is reserved
	// geometry; both keep the same rhythm as the real slots.
	if(Index < 0 || Index >= CVisualId::SPECTATOR_POSITIONS)
	{
		*pX = 0.0f;
		*pY = 0.0f;
		return;
	}
	constexpr float DEG_TO_RAD = 3.14159265358979323846f / 180.0f;
	const bool Right = Index >= 3;
	const float Angle = SpectatorArcAngle(Index) * DEG_TO_RAD;
	const float Outward = SPECTATOR_ARC_RX * std::cos(Angle);
	*pX = Right ? Outward : -Outward;
	*pY = SPECTATOR_ARC_CENTER_Y - SPECTATOR_ARC_RY * std::sin(Angle);
}

void ResetProjectionViewFlags(CProjectionInput &Input)
{
	Input.m_LanguageRoomVisible = false;
	Input.m_ResourceRoomVisible = false;
	Input.m_LobbyVisible = false;
	Input.m_SpectatorView = false;
	Input.m_VerificationVisible = false;
	Input.m_pVerification = nullptr;
	Input.m_ResourceVisible = 0;
	Input.m_ResourceSettled = 0;
	Input.m_ResourceElapsed = 0;
	Input.m_ItemWheelVisible = false;
	Input.m_ItemWheelTargetIsSpectator = false;
	Input.m_ItemWheelTargetSeat = -1;
	Input.m_ItemWheelTargetSpectatorSlot = -1;
}

void ButtonPosition(const CProjectionInput &Input, int Button, float *pX, float *pY)
{
	// Drawing, hit testing and the acceptance driver share this mapping: the
	// spectator LEAVE and the verification CONFIRM must never be drawn at one
	// point and tested at another.
	if(Input.m_VerificationVisible && Button == 1)
	{
		*pX = CLayout::VERIFICATION_CONFIRM_X;
		*pY = CLayout::VERIFICATION_CONFIRM_Y;
		return;
	}
	if(Input.m_SpectatorView && Button == 1)
	{
		CLayout::SpectatorLeaveOffset(pX, pY);
		return;
	}
	CLayout::ButtonOffset(Button, pX, pY);
}

void CLayout::TableCardOffset(int Index, int Count, float *pX, float *pY)
{
	// Every play lands on the same centred row. The table belongs to nobody, so
	// a play from the left seat may not sit on the left: it is the middle of the
	// screen for every viewer.
	const int Shown = std::max(1, Count);
	const float StartX = -TABLE_CARD_STEP_X * static_cast<float>(Shown - 1) * 0.5f;
	*pX = StartX + TABLE_CARD_STEP_X * static_cast<float>(Index);
	*pY = TABLE_CENTER_Y;
}

void CLayout::SeatToggleOffset(int RelativeSeat, float *pX, float *pY)
{
	float SeatX = 0.0f, SeatY = 0.0f;
	SeatOffset(RelativeSeat, &SeatX, &SeatY);
	// Inset towards the table centre, so the switch stays inside the aiming
	// radius after the seats moved out to 180. Relative seat 1 is the right
	// hand opponent, relative seat 2 the left one.
	*pX = SeatX + (RelativeSeat == 1 ? -SEAT_TOGGLE_INSET_X : SEAT_TOGGLE_INSET_X);
	*pY = SeatY + SEAT_TOGGLE_OFFSET_Y;
}

void CLayout::SeatLabelOffset(int RelativeSeat, float *pX, float *pY)
{
	if(RelativeSeat == 0)
	{
		// The viewer's own label sits in the lower left corner, opposite the
		// commit hint. It must not use the side offset below: relative seat 0 is
		// the anchor, so `SeatX - 140` would put the plate on the local tee.
		*pX = SELF_SEAT_LABEL_X;
		*pY = SELF_SEAT_LABEL_Y;
		return;
	}
	float SeatX = 0.0f, SeatY = 0.0f;
	SeatOffset(RelativeSeat, &SeatX, &SeatY);
	// Out to the side of the seat, at the same height: the plate reads as a side
	// banner next to the opponent instead of covering its cards or its name.
	*pX = SeatX + (RelativeSeat == 1 ? SEAT_LABEL_OFFSET_X : -SEAT_LABEL_OFFSET_X);
	*pY = SeatY;
}

void CLayout::OpponentBackOffset(int RelativeSeat, int Index, int Count, float *pX, float *pY)
{
	// Two rows under the opponent, so a full twenty card hand stays a compact
	// block instead of a line wider than the visible table.
	const int Row = Index / OPPONENT_CARDS_PER_ROW;
	const int Col = Index % OPPONENT_CARDS_PER_ROW;
	const int InThisRow = std::max(1, std::min(OPPONENT_CARDS_PER_ROW, Count - Row * OPPONENT_CARDS_PER_ROW));

	float SeatX = 0.0f, SeatY = 0.0f;
	SeatOffset(RelativeSeat, &SeatX, &SeatY);
	*pX = SeatX + (static_cast<float>(Col) - (static_cast<float>(InThisRow) - 1.0f) * 0.5f) * OPPONENT_STEP_X;
	// Kept tight under the seat: the centred play row sits below these rows, so
	// the two never overlap even for a full hand.
	*pY = SeatY + OPPONENT_FIRST_ROW_Y + static_cast<float>(Row) * OPPONENT_ROW_STEP_Y;
}

void CLayout::LanguageOptionOffset(int Index, float *pX, float *pY)
{
	// Left option (0, Chinese) sits on the left of the local tee, right option
	// (1, English) on the right. Both are on the centre height so the choice
	// reads as a symmetric left/right pick.
	*pX = Index == 0 ? -LANGUAGE_OPTION_X : LANGUAGE_OPTION_X;
	*pY = LANGUAGE_OPTION_Y;
}

void CLayout::ResourceSkinOffset(int Index, int Count, float *pX, float *pY)
{
	// A fixed grid, filled left to right and top to bottom. The entries are only
	// pictures, so unlike the hand they do not need to be hit tested.
	(void)Count;
	const int Row = Index / RESOURCE_COLUMNS;
	const int Col = Index % RESOURCE_COLUMNS;
	*pX = RESOURCE_FIRST_X + RESOURCE_STEP_X * static_cast<float>(Col);
	*pY = RESOURCE_FIRST_Y + RESOURCE_STEP_Y * static_cast<float>(Row);
}

void CLayout::ItemWheelOptionOffset(bool IsSpectatorTarget, float TargetX, float TargetY, int OptionIndex, float *pX, float *pY)
{
	// Right-side targets mirror inward to the left; left and centre targets open
	// inward to the right. This keeps both options away from the screen edge and
	// clear of neighbouring avatars.
	const float Sign = TargetX > 0.0f ? -1.0f : 1.0f;
	constexpr float DEG_TO_RAD = 3.14159265358979323846f / 180.0f;
	if(!IsSpectatorTarget)
	{
		const float HalfRad = ITEM_SEAT_WHEEL_HALF_ANGLE_DEG * DEG_TO_RAD;
		*pX = TargetX + Sign * ITEM_SEAT_WHEEL_RADIUS * std::cos(HalfRad);
		*pY = TargetY + (OptionIndex == 0 ? -1.0f : 1.0f) * ITEM_SEAT_WHEEL_RADIUS * std::sin(HalfRad);
		return;
	}
	const float AbsX = std::fabs(TargetX);
	const float BaseAngle = std::atan2(ITEM_SPECTATOR_INWARD_Y - TargetY, AbsX);
	const float HalfRad = ITEM_SPECTATOR_WHEEL_HALF_ANGLE_DEG * DEG_TO_RAD;
	const float Angle = BaseAngle + (OptionIndex == 0 ? -HalfRad : HalfRad);
	*pX = TargetX + Sign * ITEM_SPECTATOR_WHEEL_RADIUS * std::cos(Angle);
	*pY = TargetY + ITEM_SPECTATOR_WHEEL_RADIUS * std::sin(Angle);
}

void LookDirection(int FromRelativeSeat, int ToRelativeSeat, float *pTargetX, float *pTargetY)
{
	float FromX = 0.0f, FromY = 0.0f;
	float ToX = 0.0f, ToY = 0.0f;
	CLayout::SeatOffset(FromRelativeSeat, &FromX, &FromY);
	CLayout::SeatOffset(ToRelativeSeat, &ToX, &ToY);
	vec2 Dir(ToX - FromX, ToY - FromY);
	const float DirLength = length(Dir);
	if(DirLength < 0.001f)
		Dir = vec2(0.0f, 1.0f);
	else
		Dir = Dir * (1.0f / DirLength);
	*pTargetX = Dir.x;
	*pTargetY = Dir.y;
}

void MapTablePoint(float SourceX, float SourceY, int SourceViewerSeat, int DestViewerSeat, int SeatCount,
	float *pOutX, float *pOutY)
{
	if(SeatCount != TABLE_SEATS)
	{
		*pOutX = SourceX;
		*pOutY = SourceY;
		return;
	}
	float P0x = 0.0f, P0y = 0.0f, P1x = 0.0f, P1y = 0.0f, P2x = 0.0f, P2y = 0.0f;
	CLayout::SeatOffset(0, &P0x, &P0y);
	CLayout::SeatOffset(1, &P1x, &P1y);
	CLayout::SeatOffset(2, &P2x, &P2y);
	const float V1x = P1x - P0x, V1y = P1y - P0y;
	const float V2x = P2x - P0x, V2y = P2y - P0y;
	const float Det = V1x * V2y - V2x * V1y;
	if(std::fabs(Det) < 1e-6f)
	{
		*pOutX = SourceX;
		*pOutY = SourceY;
		return;
	}
	const float Dx = SourceX - P0x, Dy = SourceY - P0y;
	const float W1 = (Dx * V2y - V2x * Dy) / Det;
	const float W2 = (V1x * Dy - Dx * V1y) / Det;
	const float W0 = 1.0f - W1 - W2;

	float aSeatWeight[TABLE_SEATS];
	if(SourceViewerSeat < 0)
	{
		aSeatWeight[0] = W0;
		aSeatWeight[1] = W1;
		aSeatWeight[2] = W2;
	}
	else
	{
		aSeatWeight[(SourceViewerSeat + 0) % TABLE_SEATS] = W0;
		aSeatWeight[(SourceViewerSeat + 1) % TABLE_SEATS] = W1;
		aSeatWeight[(SourceViewerSeat + 2) % TABLE_SEATS] = W2;
	}

	float OutX = 0.0f, OutY = 0.0f;
	for(int Seat = 0; Seat < TABLE_SEATS; Seat++)
	{
		const int Relative = RelativeSeat(Seat, DestViewerSeat, TABLE_SEATS);
		float SX = 0.0f, SY = 0.0f;
		CLayout::SeatOffset(Relative, &SX, &SY);
		OutX += aSeatWeight[Seat] * SX;
		OutY += aSeatWeight[Seat] * SY;
	}
	*pOutX = OutX;
	*pOutY = OutY;
}

void SeatLookDirection(int Seat, float SourceX, float SourceY, int ViewerSeat, int SeatCount,
	float *pTargetX, float *pTargetY)
{
	float MappedX = 0.0f, MappedY = 0.0f;
	MapTablePoint(SourceX, SourceY, Seat, ViewerSeat, SeatCount, &MappedX, &MappedY);
	const int Relative = RelativeSeat(Seat, ViewerSeat, SeatCount);
	float FromX = 0.0f, FromY = 0.0f;
	CLayout::SeatOffset(Relative, &FromX, &FromY);
	vec2 Dir(MappedX - FromX, MappedY - FromY);
	const float DirLength = length(Dir);
	if(DirLength < 0.001f)
	{
		*pTargetX = 0.0f;
		*pTargetY = 1.0f;
		return;
	}
	Dir = Dir * (1.0f / DirLength);
	*pTargetX = Dir.x;
	*pTargetY = Dir.y;
}

void SpectatorLookPointDirection(int Slot, float SourceX, float SourceY, int ViewerSeat, int SeatCount,
	float *pTargetX, float *pTargetY)
{
	float MappedX = 0.0f, MappedY = 0.0f;
	MapTablePoint(SourceX, SourceY, -1, ViewerSeat, SeatCount, &MappedX, &MappedY);
	float FromX = 0.0f, FromY = 0.0f;
	CLayout::SpectatorOffset(Slot, &FromX, &FromY);
	vec2 Dir(MappedX - FromX, MappedY - FromY);
	const float DirLength = length(Dir);
	if(DirLength < 0.001f)
	{
		*pTargetX = 0.0f;
		*pTargetY = 1.0f;
		return;
	}
	Dir = Dir * (1.0f / DirLength);
	*pTargetX = Dir.x;
	*pTargetY = Dir.y;
}

int ResolveSpectatorLookSeat(float TargetX, float TargetY, int SeatCount)
{
	// The watcher aims from its own tee, which sits on the table anchor, and not
	// from the arc slot it is drawn at. That matters: from a slot at the far end
	// of the arc the two opponent seats are only about four degrees apart, so a
	// vote cast there could not tell them apart. From the anchor they are more
	// than sixty degrees apart, which is what a watcher's cursor actually selects.
	if(SeatCount <= 0)
		return -1;
	const vec2 Aim(TargetX, TargetY);
	const float AimLength = length(Aim);
	if(AimLength < 0.001f)
		return -1;
	const vec2 Unit = Aim * (1.0f / AimLength);

	// Two seats can be close together on screen, so the winner also has to be
	// clearly ahead of the runner up. A cursor aimed between two opponents is
	// read as "the table", not as one of them.
	constexpr float MIN_COS = 0.70f;
	constexpr float MIN_MARGIN = 0.10f;
	int Best = -1;
	float BestCos = -2.0f;
	float SecondCos = -2.0f;
	for(int Seat = 0; Seat < SeatCount && Seat < MAX_SEATS; Seat++)
	{
		const int Relative = RelativeSeat(Seat, -1, SeatCount);
		if(Relative < 0)
			continue;
		float SeatX = 0.0f, SeatY = 0.0f;
		CLayout::SeatOffset(Relative, &SeatX, &SeatY);
		const vec2 Dir(SeatX, SeatY);
		const float DirLength = length(Dir);
		if(DirLength < 0.001f)
			continue;
		const float Cos = Unit.x * (Dir.x / DirLength) + Unit.y * (Dir.y / DirLength);
		if(Cos > BestCos)
		{
			SecondCos = BestCos;
			BestCos = Cos;
			Best = Seat;
		}
		else if(Cos > SecondCos)
		{
			SecondCos = Cos;
		}
	}
	if(Best < 0 || BestCos < MIN_COS)
		return -1;
	if(SecondCos > -2.0f && BestCos - SecondCos < MIN_MARGIN)
		return -1;
	return Best;
}

void SpectatorLookDirection(int Slot, int LookSeat, int ViewerSeat, int SeatCount, float *pTargetX, float *pTargetY)
{
	// Where a watcher is drawn is not where it aims from, and the two roles use
	// different origins on purpose:
	//   * the decision which seat is being watched is taken at the anchor, which is
	//     where the watcher's cursor is anchored (ResolveSpectatorLookSeat);
	//   * the direction drawn is read off the avatar's own arc slot, because the
	//     eyes of that avatar have to point at the seat it names from where it is
	//     drawn. A viewer would otherwise see the gaze start somewhere the body is
	//     not.
	// The target uses the viewer's own rotation, so "A looks at B" stays "A looks
	// at B" for every client, exactly like the seat avatars.
	if(LookSeat < 0 || SeatCount <= 0)
	{
		*pTargetX = 0.0f;
		*pTargetY = 1.0f;
		return;
	}
	const int LookRelative = RelativeSeat(LookSeat, ViewerSeat, SeatCount);
	if(LookRelative < 0)
	{
		*pTargetX = 0.0f;
		*pTargetY = 1.0f;
		return;
	}
	float FromX = 0.0f, FromY = 0.0f;
	float ToX = 0.0f, ToY = 0.0f;
	CLayout::SpectatorOffset(Slot, &FromX, &FromY);
	CLayout::SeatOffset(LookRelative, &ToX, &ToY);
	vec2 Dir(ToX - FromX, ToY - FromY);
	const float DirLength = length(Dir);
	if(DirLength < 0.001f)
	{
		*pTargetX = 0.0f;
		*pTargetY = 1.0f;
		return;
	}
	Dir = Dir * (1.0f / DirLength);
	*pTargetX = Dir.x;
	*pTargetY = Dir.y;
}

CProjection BuildProjection(const CTableSession &Session, int ViewerSeat, const CProjectionInput &Input)
{
	CProjection Projection;
	Projection.m_ViewerSeat = ViewerSeat;
	Projection.m_PublicOnly = ViewerSeat < 0;

	const int SeatCount = Session.SeatCount();
	const bool Dealing = IsDealing(Session);
	const int DealElapsed = Input.m_SessionTick - Input.m_StateStartTick;

	// Avatars first, so their ids are the ones the caller assigned.
	for(int Seat = 0; Seat < SeatCount; Seat++)
	{
		const int Relative = RelativeSeat(Seat, ViewerSeat, SeatCount);
		if(Relative < 0)
			continue;
		const int Id = Input.m_aAvatarId[Relative];
		if(Id < 0)
			continue;
		if(static_cast<int>(Projection.m_Tees.size()) >= MAX_VISUAL_TEES)
			break;

		float OffsetX = 0.0f, OffsetY = 0.0f;
		CLayout::SeatOffset(Relative, &OffsetX, &OffsetY);

		CVisualTee Tee;
		Tee.m_Id = Id;
		Tee.m_Slot = CVisualId::Avatar(Seat);
		Tee.m_Role = EVisualRole::AVATAR;
		Tee.m_Seat = Seat;
		Tee.m_RelativeSeat = Relative;
		Tee.m_X = OffsetX;
		Tee.m_Y = OffsetY;
		// The avatar represents a person, so its name stays. A seat held by the
		// server uses the identity of the last owner, which the controller keeps.
		if(Input.m_pSeatIdentity != nullptr)
			ApplyIdentity(Tee, Input.m_pSeatIdentity[Seat]);
		if(Tee.m_aSkin[0] == '\0')
			SetSkin(Tee, "default");
		Tee.m_Score = Input.m_pSeatPoints != nullptr ? ClampPointsForDisplay(Input.m_pSeatPoints[Seat]) : Session.Seat(Seat).m_Score;
		Tee.m_Emote = (Input.m_pSeatEmotes != nullptr && Seat >= 0 && Seat < MAX_SEATS) ? Input.m_pSeatEmotes[Seat] : EMOTE_NORMAL;

		// Eyes: a continuous aim point is mapped through the seat triangle so the
		// gaze interpolates smoothly between seats and can also look outside the
		// table. A discrete target seat remains as the fallback.
		float TargetX = 0.0f, TargetY = 1.0f;
		if(Input.m_pLookTarget != nullptr && Seat >= 0 && Seat < MAX_SEATS && Input.m_pLookTarget[Seat].m_Valid)
		{
			SeatLookDirection(Seat, Input.m_pLookTarget[Seat].m_X, Input.m_pLookTarget[Seat].m_Y, ViewerSeat, SeatCount,
				&TargetX, &TargetY);
		}
		else
		{
			int LookSeat = -1;
			if(Input.m_pLookTargetSeat != nullptr)
				LookSeat = Input.m_pLookTargetSeat[Seat];
			if(LookSeat >= 0)
			{
				const int LookRelative = RelativeSeat(LookSeat, ViewerSeat, SeatCount);
				LookDirection(Relative, LookRelative, &TargetX, &TargetY);
			}
			else
			{
				// Looking at own cards: downwards.
				TargetX = 0.0f;
				TargetY = 1.0f;
			}
		}
		Tee.m_TargetX = TargetX;
		Tee.m_TargetY = TargetY;

		// The countdown only means something for the seat that has to act. Every
		// other seat reports a zero window, which the client draws as no bar.
		if(Seat >= 0 && Seat < MAX_SEATS)
		{
			Tee.m_FreezeStart = Input.m_aFreezeStart[Seat];
			Tee.m_FreezeEnd = Input.m_aFreezeEnd[Seat];
		}

		Projection.m_Tees.push_back(Tee);
	}

	// Cards and buttons come from a compact slot range after the avatars.
	for(int Relative = 0; Relative < SeatCount; Relative++)
	{
		// Only the viewer ever sees card faces. Everyone else gets card backs.
		// A spectator (ViewerSeat < 0) sees backs for every seat, so a demo or a
		// watcher can never read a hand.
		const int Seat = ViewerSeat < 0 ? Relative : (ViewerSeat + Relative) % SeatCount;
		if(Seat < 0 || Seat >= SeatCount)
			continue;
		const CSeatState &SeatState = Session.Seat(Seat);
		const int HandSize = static_cast<int>(SeatState.m_Hand.size());
		if(HandSize <= 0)
			continue;

		if(Relative == 0 && ViewerSeat >= 0)
		{
			const int Visible = std::min(HandSize, std::max(0, Input.m_VisibleHandCards));
			for(int Index = 0; Index < Visible; Index++)
			{
				if(static_cast<int>(Projection.m_Tees.size()) >= MAX_VISUAL_TEES)
					break;

				float OffsetX = 0.0f, OffsetY = 0.0f;
				CLayout::HandCardOffset(Index, false, &OffsetX, &OffsetY);

				CVisualTee Tee;
				Tee.m_Seat = Seat;
				Tee.m_RelativeSeat = 0;
				Tee.m_CardIndex = Index;
				Tee.m_Score = Index + 1;

				if(Dealing)
				{
					// Dealing is public: only the number of cards is visible, never
					// which card it is. A card face here would hand the viewer its own
					// cards before the animation finished, and the skin name alone
					// already identifies a card.
					float DealX = 0.0f, DealY = 0.0f;
					if(!DealCardPosition(Index, DealElapsed, OffsetX, OffsetY, &DealX, &DealY))
						continue;
					Tee.m_Id = Input.m_aVisualId[CVisualId::OwnCard(Index)];
					Tee.m_Slot = CVisualId::OwnCard(Index);
					Tee.m_Role = EVisualRole::CARD_BACK;
					Tee.m_X = DealX;
					Tee.m_Y = DealY;
					ClearName(Tee);
					SetSkin(Tee, "ddz1_back");
				}
				else
				{
					const CCard &Card = SeatState.m_Hand[Index];
					const bool Selected = Input.m_pSelected != nullptr && Input.m_pSelected[Index];
					if(Selected)
						CLayout::HandCardOffset(Index, true, &OffsetX, &OffsetY);

					Tee.m_Id = Input.m_aVisualId[CVisualId::OwnCard(Index)];
					Tee.m_Slot = CVisualId::OwnCard(Index);
					Tee.m_Role = EVisualRole::CARD_FACE;
					Tee.m_X = OffsetX;
					Tee.m_Y = OffsetY;
					// The skin is the card: a name plate would be drawn over the face.
					FormatSkinName(Card, Tee.m_aSkin, sizeof(Tee.m_aSkin));
				}

				if(Tee.m_Id >= 0)
					Projection.m_Tees.push_back(Tee);
			}
		}
		else
		{
			// Only the viewer's own hand is private to it. Every other hand is a fan
			// of backs, except the hand of a seat that has publicly revealed: a
			// reveal makes that whole hand public, so every viewer reads the same
			// faces. A hand that was not revealed stays backs for everyone, so this
			// never leaks hidden cards, and the dealing window hides every face.
			const bool Revealed = !Dealing && SeatState.m_Revealed;
			const int Backs = std::min(HandSize, MAX_OPPONENT_BACKS);
			for(int Index = 0; Index < Backs; Index++)
			{
				if(static_cast<int>(Projection.m_Tees.size()) >= MAX_VISUAL_TEES)
					break;

				float FinalX = 0.0f, FinalY = 0.0f;
				CLayout::OpponentBackOffset(Relative, Index, Backs, &FinalX, &FinalY);

				if(Dealing)
				{
					float DealX = 0.0f, DealY = 0.0f;
					if(!DealCardPosition(Index, DealElapsed, FinalX, FinalY, &DealX, &DealY))
						continue;
					FinalX = DealX;
					FinalY = DealY;
				}

				CVisualTee Tee;
				Tee.m_Id = Input.m_aVisualId[CVisualId::OpponentBack(Relative, Index)];
				Tee.m_Slot = CVisualId::OpponentBack(Relative, Index);
				Tee.m_Role = Revealed ? EVisualRole::CARD_FACE : EVisualRole::CARD_BACK;
				Tee.m_Seat = Seat;
				Tee.m_RelativeSeat = Relative;
				Tee.m_CardIndex = Index;
				Tee.m_X = FinalX;
				Tee.m_Y = FinalY;
				ClearName(Tee);
				if(Revealed)
				{
					// The same slot, position and ordinal as the back it replaces,
					// so the client swaps one object for another in place instead
					// of animating a new card in. The skin identifies the face.
					FormatSkinName(SeatState.m_Hand[Index], Tee.m_aSkin, sizeof(Tee.m_aSkin));
				}
				else
				{
					SetSkin(Tee, "ddz1_back");
				}
				Tee.m_Score = Index + 1;
				if(Tee.m_Id >= 0)
					Projection.m_Tees.push_back(Tee);
			}
		}
	}

	// Public last play, sliding from the owner towards the table.
	if(Input.m_pLastPlayCards != nullptr && !Input.m_pLastPlayCards->empty() && Input.m_LastPlaySeat >= 0)
	{
		const int RelativeOwner = RelativeSeat(Input.m_LastPlaySeat, ViewerSeat, SeatCount);
		const int Count = static_cast<int>(Input.m_pLastPlayCards->size());
		float Progress = 1.0f;
		if(Input.m_LastPlayTick >= 0)
			Progress = Clamp01(static_cast<float>(Input.m_SessionTick - Input.m_LastPlayTick) / PLAY_ANIM_TICKS);
		float OwnerX = 0.0f, OwnerY = 0.0f;
		CLayout::SeatOffset(RelativeOwner, &OwnerX, &OwnerY);

		for(int Index = 0; Index < Count; Index++)
		{
			if(static_cast<int>(Projection.m_Tees.size()) >= MAX_VISUAL_TEES)
				break;
			if(Index >= CVisualId::PLAYED_CARDS)
				break;
			float OffsetX = 0.0f, OffsetY = 0.0f;
			CLayout::TableCardOffset(Index, Count, &OffsetX, &OffsetY);
			// The slide starts at the owner and ends on the shared centre row, so
			// every viewer sees the card land in the middle of the table.
			OffsetX = OwnerX + (OffsetX - OwnerX) * Progress;
			OffsetY = OwnerY + (OffsetY - OwnerY) * Progress;

			const CCard &Card = (*Input.m_pLastPlayCards)[Index];
			CVisualTee Tee;
			Tee.m_Id = Input.m_aVisualId[CVisualId::PlayedCard(Index)];
			Tee.m_Slot = CVisualId::PlayedCard(Index);
			Tee.m_Role = EVisualRole::PLAYED_CARD;
			Tee.m_Seat = Input.m_LastPlaySeat;
			Tee.m_RelativeSeat = RelativeOwner;
			Tee.m_CardIndex = Index;
			Tee.m_X = OffsetX;
			Tee.m_Y = OffsetY;
			// Public information, and again identified by the skin only.
			FormatSkinName(Card, Tee.m_aSkin, sizeof(Tee.m_aSkin));
			Tee.m_Score = Index + 1;
			if(Tee.m_Id >= 0)
				Projection.m_Tees.push_back(Tee);
		}
	}

	// The three bottom cards. Before the landlord is known they are three backs
	// in the middle of the table, and no card value is read at all: the reveal of
	// the landlord is what makes them public. The deal itself is skipped, because
	// the shuffle animation already owns the table centre in that window.
	const int LandlordSeat = Session.LandlordSeat();
	if(!Dealing && LandlordSeat < 0)
	{
		for(int Index = 0; Index < CVisualId::BOTTOM_CARDS; Index++)
		{
			if(static_cast<int>(Projection.m_Tees.size()) >= MAX_VISUAL_TEES)
				break;
			const int Slot = CVisualId::BottomCard(Index);
			const int Id = Input.m_aVisualId[Slot];
			if(Id < 0)
				continue;
			float OffsetX = 0.0f, OffsetY = 0.0f;
			CLayout::TableCardOffset(Index, CVisualId::BOTTOM_CARDS, &OffsetX, &OffsetY);

			CVisualTee Tee;
			Tee.m_Id = Id;
			Tee.m_Slot = Slot;
			Tee.m_Role = EVisualRole::BOTTOM_CARD;
			Tee.m_Seat = -1;
			Tee.m_RelativeSeat = -1;
			Tee.m_CardIndex = Index;
			Tee.m_X = OffsetX;
			Tee.m_Y = OffsetY;
			ClearName(Tee);
			SetSkin(Tee, "ddz1_back");
			Tee.m_Score = Index + 1;
			Projection.m_Tees.push_back(Tee);
		}
	}

	// Once the landlord is known the same three objects carry faces and stay
	// at the table centre for the 3 second hold of BOTTOM_REVEAL, then fly into
	// the landlord's hand once the session delivers them. They keep their ids
	// across the snapshots of the window, so the client interpolates the flight
	// instead of teleporting the cards; after the flight they disappear, because
	// the cards are already part of the hand that the seat loop above projects.
	if(!Dealing && LandlordSeat >= 0 && Input.m_pBottomCards != nullptr)
	{
		const int RelativeLandlord = RelativeSeat(LandlordSeat, ViewerSeat, SeatCount);
		const int Count = std::min(static_cast<int>(Input.m_pBottomCards->size()), CVisualId::BOTTOM_CARDS);
		if(!Session.BottomCardsDelivered())
		{
			for(int Index = 0; Index < Count; Index++)
			{
				if(static_cast<int>(Projection.m_Tees.size()) >= MAX_VISUAL_TEES)
					break;
				const int Slot = CVisualId::BottomCard(Index);
				const int Id = Input.m_aVisualId[Slot];
				if(Id < 0)
					continue;
				float StartX = 0.0f, StartY = 0.0f;
				CLayout::TableCardOffset(Index, CVisualId::BOTTOM_CARDS, &StartX, &StartY);

				CVisualTee Tee;
				Tee.m_Id = Id;
				Tee.m_Slot = Slot;
				Tee.m_Role = EVisualRole::BOTTOM_CARD;
				Tee.m_Seat = LandlordSeat;
				Tee.m_RelativeSeat = RelativeLandlord;
				Tee.m_CardIndex = Index;
				Tee.m_X = StartX;
				Tee.m_Y = StartY;
				// Public from the moment the landlord exists, and identified by
				// the skin only, exactly like a played card.
				FormatSkinName((*Input.m_pBottomCards)[Index], Tee.m_aSkin, sizeof(Tee.m_aSkin));
				Tee.m_Score = Index + 1;
				Projection.m_Tees.push_back(Tee);
			}
		}
		else
		{
			const int FlyStartTick = Input.m_BottomDeliveredTick >= 0 ? Input.m_BottomDeliveredTick : Input.m_LandlordAssignedTick;
			if(FlyStartTick >= 0)
			{
				const float Elapsed = static_cast<float>(Input.m_SessionTick - FlyStartTick);
				if(Elapsed >= 0.0f && Elapsed < BOTTOM_CARD_REVEAL_TICKS)
				{
					const float Progress = Clamp01(Elapsed / BOTTOM_CARD_REVEAL_TICKS);
					float LandlordX = 0.0f, LandlordY = 0.0f;
					BottomCardTarget(RelativeLandlord, ViewerSeat >= 0, &LandlordX, &LandlordY);
					for(int Index = 0; Index < Count; Index++)
					{
						if(static_cast<int>(Projection.m_Tees.size()) >= MAX_VISUAL_TEES)
							break;
						const int Slot = CVisualId::BottomCard(Index);
						const int Id = Input.m_aVisualId[Slot];
						if(Id < 0)
							continue;
						float StartX = 0.0f, StartY = 0.0f;
						CLayout::TableCardOffset(Index, CVisualId::BOTTOM_CARDS, &StartX, &StartY);

						CVisualTee Tee;
						Tee.m_Id = Id;
						Tee.m_Slot = Slot;
						Tee.m_Role = EVisualRole::BOTTOM_CARD;
						Tee.m_Seat = LandlordSeat;
						Tee.m_RelativeSeat = RelativeLandlord;
						Tee.m_CardIndex = Index;
						Tee.m_X = StartX + (LandlordX - StartX) * Progress;
						Tee.m_Y = StartY + (LandlordY - StartY) * Progress;
						FormatSkinName((*Input.m_pBottomCards)[Index], Tee.m_aSkin, sizeof(Tee.m_aSkin));
						Tee.m_Score = Index + 1;
						Projection.m_Tees.push_back(Tee);
					}
				}
			}
		}
	}

	// Identity plates of the three seats: one LANDLORD or two FARMER, drawn with
	// the fully transparent skin so only the name plate is visible. The real
	// name stays on the seat avatar, which keeps its own identity. A spectator
	// gets the same three plates, because the role of a seat is public once the
	// landlord is known; a viewer without a seat has no hand to read its own role
	// from, so it needs the plate just as much as the seated players do.
	if(LandlordSeat >= 0)
	{
		for(int Relative = 0; Relative < SeatCount; Relative++)
		{
			if(static_cast<int>(Projection.m_Tees.size()) >= MAX_VISUAL_TEES)
				break;
			// A seated viewer sees the table rotated around itself; a spectator
			// has no own seat, so relative and authoritative seat are the same.
			const int Seat = ViewerSeat >= 0 ? (ViewerSeat + Relative) % SeatCount : Relative;
			// Relative seat 0 owns no label slot of its own: its plate borrows the
			// slot of the first lobby switch, which no table view projects.
			const int Slot = Relative == 0 ? CVisualId::SelfSeatLabel() : CVisualId::SeatLabel(Relative);
			const int Id = Input.m_aVisualId[Slot];
			if(Id < 0)
				continue;
			float OffsetX = 0.0f, OffsetY = 0.0f;
			CLayout::SeatLabelOffset(Relative, &OffsetX, &OffsetY);

			CVisualTee Tee;
			Tee.m_Id = Id;
			Tee.m_Slot = Slot;
			Tee.m_Role = EVisualRole::SEAT_LABEL;
			Tee.m_Seat = Seat;
			Tee.m_RelativeSeat = Relative;
			Tee.m_X = OffsetX;
			Tee.m_Y = OffsetY;
			SetName(Tee, SeatRoleLabel(Session, Seat, Input.m_Language));
			// A fully transparent skin: the tee body must not cover the table, so
			// the colour is taken from the skin rather than customised.
			SetSkin(Tee, "ddz1_transparent");
			Tee.m_UseCustomColor = 0;
			Tee.m_Country = -1;
			Tee.m_Score = Seat + 1;
			Projection.m_Tees.push_back(Tee);
		}
	}

	// The table's own LEAVE. It is offered to a seated viewer only; a spectator
	// keeps the single LEAVE of the spectator view.
	if(ViewerSeat >= 0 && Input.m_TableLeaveEnabled &&
		static_cast<int>(Projection.m_Tees.size()) < MAX_VISUAL_TEES)
	{
		AppendButton(Projection, Input, 0, CVisualId::TableLeave(), "Leave", CLayout::TABLE_LEAVE_X, CLayout::TABLE_LEAVE_Y);
	}
	if(ViewerSeat >= 0 && Input.m_DelegateButtonEnabled &&
		static_cast<int>(Projection.m_Tees.size()) < MAX_VISUAL_TEES)
	{
		const char *pLabel = Input.m_pDelegateButtonLabel != nullptr ? Input.m_pDelegateButtonLabel : "Auto";
		AppendButton(Projection, Input, 0, CVisualId::DelegateButton(), pLabel, CLayout::DELEGATE_BUTTON_X, CLayout::DELEGATE_BUTTON_Y);
	}

	// Buttons are only usable by a seated viewer. A spectator sees no button
	// here; its leave button is added by BuildSpectatorButtons.
	for(int Button = 0; Button < 4; Button++)
	{
		if(!Input.m_aButtons[Button])
			continue;
		if(static_cast<int>(Projection.m_Tees.size()) >= MAX_VISUAL_TEES)
			break;

		float OffsetX = 0.0f, OffsetY = 0.0f;
		// Seated table phase buttons always stay on the central row, even if a
		// caller passes a CProjectionInput with a stale non-table view flag.
		if(ViewerSeat >= 0)
			CLayout::ButtonOffset(Button, &OffsetX, &OffsetY);
		else
			ButtonPosition(Input, Button, &OffsetX, &OffsetY);
		const char *pLabel = Input.m_apButtonNames[Button] != nullptr ? Input.m_apButtonNames[Button] : "?";
		AppendButton(Projection, Input, Button, CVisualId::Button(Button), pLabel, OffsetX, OffsetY);
	}

	// Lobby AI switches. They sit above the other seats and only exist while the
	// table is still in the lobby, because a mid hand change of who holds a seat
	// would move cards between players.
	if(Input.m_SeatTogglesEnabled && ViewerSeat >= 0)
	{
		for(int Relative = 1; Relative < SeatCount; Relative++)
		{
			const int Seat = (ViewerSeat + Relative) % SeatCount;
			if(!Input.m_aSeatToggleVisible[Seat])
				continue;
			if(static_cast<int>(Projection.m_Tees.size()) >= MAX_VISUAL_TEES)
				break;

			float OffsetX = 0.0f, OffsetY = 0.0f;
			CLayout::SeatToggleOffset(Relative, &OffsetX, &OffsetY);

			CVisualTee Tee;
			Tee.m_Id = Input.m_aVisualId[CVisualId::SeatToggle(Relative)];
			Tee.m_Slot = CVisualId::SeatToggle(Relative);
			Tee.m_Role = EVisualRole::BUTTON;
			Tee.m_Seat = Seat;
			Tee.m_RelativeSeat = Relative;
			Tee.m_CardIndex = Relative - 1;
			Tee.m_X = OffsetX;
			Tee.m_Y = OffsetY;
			ClearName(Tee);
			{
				char aSkin[MAX_SKIN_LENGTH];
				FormatButtonSkinName(Input.m_Language, Input.m_aSeatBotChoices[Seat] ? "ai" : "human", aSkin, sizeof(aSkin));
				SetSkin(Tee, aSkin);
			}
			Tee.m_Score = 0;
			if(Tee.m_Id >= 0)
				Projection.m_Tees.push_back(Tee);
		}
	}

	// Commit hint. It only appears for the seat that has to act, and it is never
	// hit tested, so it cannot steal a click from a card or a button.
	if(Input.m_ViewerActs && ViewerSeat >= 0 && static_cast<int>(Projection.m_Tees.size()) < MAX_VISUAL_TEES)
	{
		CVisualTee Tee;
		Tee.m_Id = Input.m_aVisualId[CVisualId::Hint()];
		Tee.m_Slot = CVisualId::Hint();
		Tee.m_Role = EVisualRole::HINT;
		Tee.m_Seat = ViewerSeat;
		Tee.m_RelativeSeat = 0;
		Tee.m_X = CLayout::HINT_X;
		Tee.m_Y = CLayout::HINT_Y;
		// Looking slightly towards the table centre reads as pointing at it.
		Tee.m_TargetX = -0.8f;
		Tee.m_TargetY = 0.6f;
		SetName(Tee, Text(Input.m_Language, "SPACE / CLICK", "空格/点击"));
		SetSkin(Tee, "default");
		if(Tee.m_Id >= 0)
			Projection.m_Tees.push_back(Tee);
	}

	// Spectators of the table. They are public objects of the table views: the
	// spectator view draws them around the arc, and a seated viewer sees the same
	// arc behind the seats, so a player at the table can tell who is watching. The
	// six objects are display only in every view: they own no seat, so neither the
	// AI switch nor the hand hit test can reach them.
	AppendSpectators(Projection, Input, ViewerSeat, SeatCount);

	// Hover-triggered item wheel options. Private to one viewer: only the viewer
	// whose cursor hovers a valid opponent seat or spectator projects these two
	// options, placed around the hovered target.
	if(Input.m_ItemWheelVisible && !Input.m_SeatTogglesEnabled)
	{
		float TargetX = 0.0f, TargetY = 0.0f;
		bool ValidTarget = false;
		if(!Input.m_ItemWheelTargetIsSpectator)
		{
			const int TargetSeat = Input.m_ItemWheelTargetSeat;
			if(TargetSeat >= 0 && TargetSeat < SeatCount && TargetSeat < MAX_SEATS)
			{
				const int Relative = RelativeSeat(TargetSeat, ViewerSeat, SeatCount);
				if(!(ViewerSeat >= 0 && Relative == 0))
				{
					CLayout::SeatOffset(Relative, &TargetX, &TargetY);
					ValidTarget = true;
				}
			}
		}
		else
		{
			const int Slot = Input.m_ItemWheelTargetSpectatorSlot;
			const int Listed = std::clamp(Input.m_SpectatorCount, 0, CVisualId::SPECTATORS_SHOWN);
			if(Slot >= 0 && Slot < Listed)
			{
				CLayout::SpectatorOffset(Slot, &TargetX, &TargetY);
				ValidTarget = true;
			}
		}
		if(ValidTarget)
		{
			for(int OptionIndex = 0; OptionIndex < CVisualId::ITEM_WHEEL_OPTIONS; OptionIndex++)
			{
				if(static_cast<int>(Projection.m_Tees.size()) >= MAX_VISUAL_TEES)
					break;
				const int Slot = CVisualId::ItemWheelOption(OptionIndex);
				const int Id = Input.m_aVisualId[Slot];
				if(Id < 0)
					continue;
				float OffsetX = 0.0f, OffsetY = 0.0f;
				CLayout::ItemWheelOptionOffset(Input.m_ItemWheelTargetIsSpectator, TargetX, TargetY, OptionIndex, &OffsetX, &OffsetY);
				CVisualTee Tee;
				Tee.m_Id = Id;
				Tee.m_Slot = Slot;
				Tee.m_Role = EVisualRole::ITEM_OPTION;
				Tee.m_Seat = -1;
				Tee.m_RelativeSeat = -1;
				Tee.m_CardIndex = OptionIndex;
				Tee.m_X = OffsetX;
				Tee.m_Y = OffsetY;
				Tee.m_TargetX = 0.0f;
				Tee.m_TargetY = 1.0f;
				Tee.m_Weapon = -1;
				Tee.m_Emote = EMOTE_NORMAL;
				ClearName(Tee);
				SetSkin(Tee, OptionIndex == 0 ? "ddz1_item_egg" : "ddz1_item_tomato");
				Tee.m_UseCustomColor = 0;
				Tee.m_Country = -1;
				Tee.m_Score = OptionIndex + 1;
				Projection.m_Tees.push_back(Tee);
			}
		}
	}

	return Projection;
}

void AppendSpectators(CProjection &Projection, const CProjectionInput &Input, int ViewerSeat, int SeatCount)
{
	// The count is the real number of watchers, but only the five lowest client ids
	// are listed, which keeps the list identical for every viewer instead of
	// rotating with the viewer.
	const int Listed = std::clamp(Input.m_SpectatorCount, 0, CVisualId::SPECTATORS_SHOWN);
	for(int Index = 0; Index < Listed; Index++)
	{
		if(static_cast<int>(Projection.m_Tees.size()) >= MAX_VISUAL_TEES)
			break;
		const int Slot = CVisualId::Spectator(Index);
		const int Id = Input.m_aVisualId[Slot];
		if(Id < 0)
			continue;
		const CSpectatorVisual &Spectator = Input.m_aSpectators[Index];

		float OffsetX = 0.0f, OffsetY = 0.0f;
		CLayout::SpectatorOffset(Index, &OffsetX, &OffsetY);

		CVisualTee Tee;
		Tee.m_Id = Id;
		Tee.m_Slot = Slot;
		Tee.m_Role = EVisualRole::SPECTATOR_AVATAR;
		// A spectator is not a seat of the card game, so it owns neither a
		// seat nor a relative seat.
		Tee.m_Seat = -1;
		Tee.m_RelativeSeat = -1;
		Tee.m_CardIndex = Index;
		Tee.m_X = OffsetX;
		Tee.m_Y = OffsetY;
		// The eyes are rebuilt for this viewer instead of copying the watcher's own
		// cursor vector: the continuous table point is mapped through the same
		// triangle affine transform (falling back to the discrete look seat for
		// legacy callers).
		if(Spectator.m_HasLookPoint)
			SpectatorLookPointDirection(Index, Spectator.m_LookX, Spectator.m_LookY, ViewerSeat, SeatCount,
				&Tee.m_TargetX, &Tee.m_TargetY);
		else
			SpectatorLookDirection(Index, Spectator.m_LookSeat, ViewerSeat, SeatCount, &Tee.m_TargetX, &Tee.m_TargetY);
		Tee.m_Direction = Spectator.m_Direction;
		Tee.m_Jumped = Spectator.m_Jumped;
		// A spectator avatar is display only: never propagate a weapon or attack
		// animation even if the input still carries one from the lobby.
		Tee.m_Weapon = -1;
		Tee.m_Emote = Spectator.m_Emote;
		Tee.m_AttackTick = 0;
		ApplyIdentity(Tee, Spectator.m_Identity);
		// A watcher without a readable skin still has to be drawn, and the
		// neutral skin is the one every client has loaded.
		if(Tee.m_aSkin[0] == '\0')
			SetSkin(Tee, "default");
		// Only the real spectator may name its own slot, and an identity that
		// never became valid must not leave an empty name plate behind.
		if(!Spectator.m_Identity.m_Valid)
			ClearName(Tee);
		Tee.m_Score = ClampPointsForDisplay(Spectator.m_Points);
		Projection.m_Tees.push_back(Tee);
	}

	// More watchers than positions: the sixth object is a plain indicator. It
	// deliberately carries no name, skin, clan or pose of the spectator it
	// hides, because that would both leak an identity and read as a person
	// standing at a place nobody occupies.
	if(Input.m_SpectatorCount > CVisualId::SPECTATORS_SHOWN &&
		static_cast<int>(Projection.m_Tees.size()) < MAX_VISUAL_TEES)
	{
		const int Slot = CVisualId::Spectator(CVisualId::SPECTATOR_OVERFLOW);
		const int Id = Input.m_aVisualId[Slot];
		if(Id >= 0)
		{
			float OffsetX = 0.0f, OffsetY = 0.0f;
			CLayout::SpectatorOffset(CVisualId::SPECTATOR_OVERFLOW, &OffsetX, &OffsetY);

			CVisualTee Tee;
			Tee.m_Id = Id;
			Tee.m_Slot = Slot;
			Tee.m_Role = EVisualRole::SPECTATOR_AVATAR;
			Tee.m_Seat = -1;
			Tee.m_RelativeSeat = -1;
			Tee.m_CardIndex = CVisualId::SPECTATOR_OVERFLOW;
			Tee.m_X = OffsetX;
			Tee.m_Y = OffsetY;
			Tee.m_TargetX = 0.0f;
			Tee.m_TargetY = 1.0f;
			Tee.m_Direction = 0;
			Tee.m_Jumped = 0;
			Tee.m_Weapon = -1;
			Tee.m_Emote = EMOTE_NORMAL;
			Tee.m_AttackTick = 0;
			SetName(Tee, Text(Input.m_Language, "More than 5", "超出5个"));
			SetSkin(Tee, "default");
			Tee.m_Country = -1;
			Tee.m_UseCustomColor = 0;
			Tee.m_Score = CVisualId::SPECTATOR_OVERFLOW + 1;
			Projection.m_Tees.push_back(Tee);
		}
	}
}

CProjection BuildResourceProjection(const CProjectionInput &Input)
{
	// The resource room is a manifest, not a table: it lists the skins the
	// client has to have loaded before it sits down, and nothing else. No cards
	// of a hand, no last play, no avatars, no AI switches, so the borrowing slot
	// map (CVisualId::ResourceSlot) cannot collide with a table object.
	CProjection Projection;
	Projection.m_ViewerSeat = -1;
	Projection.m_PublicOnly = false;

	const int Visible = std::clamp(Input.m_ResourceVisible, 0, RESOURCE_LANGUAGE_SKIN_COUNT);
	for(int Index = 0; Index < Visible; Index++)
	{
		if(static_cast<int>(Projection.m_Tees.size()) >= MAX_VISUAL_TEES)
			break;
		const int Slot = CVisualId::ResourceSlot(Index);
		if(Slot < 0)
			break;
		const int Id = Input.m_aVisualId[Slot];
		if(Id < 0)
			continue;

		float FinalX = 0.0f, FinalY = 0.0f;
		CLayout::ResourceSkinOffset(Index, RESOURCE_LANGUAGE_SKIN_COUNT, &FinalX, &FinalY);
		float X = FinalX, Y = FinalY;
		// An entry that has not settled yet flies in from the pile; the ones
		// already settled keep their grid cell.
		if(Index >= Input.m_ResourceSettled)
			ResourceEntryPosition(Index, Input.m_ResourceElapsed, FinalX, FinalY, &X, &Y);

		CVisualTee Tee;
		Tee.m_Id = Id;
		Tee.m_Slot = Slot;
		Tee.m_Role = EVisualRole::RESOURCE_SKIN;
		Tee.m_Seat = -1;
		Tee.m_RelativeSeat = -1;
		Tee.m_CardIndex = Index;
		Tee.m_X = X;
		Tee.m_Y = Y;
		Tee.m_TargetX = 0.0f;
		Tee.m_TargetY = 1.0f;
		ClearName(Tee);
		SetSkin(Tee, ResourceSkinNameForLanguage(Input.m_Language, Index));
		Tee.m_Score = Index + 1;
		Projection.m_Tees.push_back(Tee);
	}

	// Three short hint lines above the room button. Their full text is the private
	// message the controller sends every ten seconds: a name field holds 15 bytes,
	// which is far less than the `F1` instruction and the URL. The hints only make
	// the room readable on its own, so a player who has not read the chat yet sees
	// that the skin address is set through `F1`. The three slots are the button
	// slots no room entry borrows, so the lines do not add a segment to COUNT.
	static const char *const s_apResourceHintsEn[CVisualId::RESOURCE_HINTS] = {
		"F1: see PM",
		"Follow PM",
		"F1: skin URL",
	};
	static const char *const s_apResourceHintsZh[CVisualId::RESOURCE_HINTS] = {
		"按F1看私聊",
		"按私聊操作",
		"F1设皮肤URL",
	};
	const char *const *pResourceHints = Input.m_Language == ELanguage::ZH ? s_apResourceHintsZh : s_apResourceHintsEn;
	constexpr float HintStepX = CLayout::RESOURCE_HINT_STEP_X;
	for(int Index = 0; Index < CVisualId::RESOURCE_HINTS; Index++)
	{
		const float X = (static_cast<float>(Index) - 1.0f) * HintStepX;
		AppendTransparentText(Projection, Input, CVisualId::ResourceHint(Index), pResourceHints[Index], X,
			CLayout::RESOURCE_HINT_Y, Index + 1);
	}

	// LOAD is the only button of the room. A client that already finished has
	// left for the lobby, so it is not offered again.
	for(int Button = 0; Button < 4; Button++)
	{
		if(!Input.m_aButtons[Button])
			continue;
		if(Input.m_apButtonNames[Button] == nullptr)
			continue;
		// Entries borrow the other slots, so only the dedicated middle slot may
		// carry the room button.
		if(Button != 1)
			continue;
		if(static_cast<int>(Projection.m_Tees.size()) >= MAX_VISUAL_TEES)
			break;
		float OffsetX = 0.0f, OffsetY = 0.0f;
		CLayout::ButtonOffset(Button, &OffsetX, &OffsetY);
		AppendButton(Projection, Input, Button, CVisualId::ResourceLoadButton(), Input.m_apButtonNames[Button], OffsetX, OffsetY);
	}

	return Projection;
}

CProjection BuildLobbyProjection(const CProjectionInput &Input)
{
	// The lobby shows what is going on at one table without giving the viewer
	// any private state: the three seats with their real names and skins, the
	// small table itself is part of the map, and the flow buttons.
	CProjection Projection;
	Projection.m_ViewerSeat = -1;
	Projection.m_PublicOnly = true;

	const int SeatCount = std::clamp(Input.m_SeatCount, 0, MAX_SEATS);
	for(int Seat = 0; Seat < SeatCount; Seat++)
	{
		const CVisualIdentity &Identity = Input.m_pSeatIdentity != nullptr ? Input.m_pSeatIdentity[Seat] : CVisualIdentity{};
		const int Id = Input.m_aVisualId[CVisualId::Avatar(Seat)];
		float X = 0.0f, Y = 0.0f;
		CLayout::LobbySeatOffset(Seat, &X, &Y);
		if(Id < 0)
			continue;
		CVisualTee Tee;
		Tee.m_Id = Id;
		Tee.m_Slot = CVisualId::Avatar(Seat);
		Tee.m_Role = EVisualRole::LOBBY_AVATAR;
		Tee.m_Seat = Seat;
		Tee.m_RelativeSeat = Seat;
		Tee.m_X = X;
		Tee.m_Y = Y;
		Tee.m_TargetX = 0.0f;
		Tee.m_TargetY = 1.0f;
		if(Identity.m_Valid)
			ApplyIdentity(Tee, Identity);
		// An empty seat keeps the neutral skin and no name; it reads as a free
		// chair rather than as a player.
		if(Tee.m_aSkin[0] == '\0')
			SetSkin(Tee, "default");
		if(!Identity.m_Valid)
			Tee.m_aName[0] = '\0';
		Tee.m_Score = Input.m_pSeatPoints != nullptr ? ClampPointsForDisplay(Input.m_pSeatPoints[Seat]) : 0;
		Tee.m_Emote = (Input.m_pSeatEmotes != nullptr && Seat >= 0 && Seat < MAX_SEATS) ? Input.m_pSeatEmotes[Seat] : EMOTE_NORMAL;
		Projection.m_Tees.push_back(Tee);
	}

	for(int Button = 0; Button < 4; Button++)
	{
		if(!Input.m_aButtons[Button])
			continue;
		if(Input.m_apButtonNames[Button] == nullptr)
			continue;
		if(Button != 1 && Button != 2)
			continue;
		float OffsetX = 0.0f, OffsetY = 0.0f;
		CLayout::ButtonOffset(Button, &OffsetX, &OffsetY);
		const int Slot = Button == 1 ? CVisualId::LobbyJoinButton() : CVisualId::LobbySpectateButton();
		AppendButton(Projection, Input, Button, Slot, Input.m_apButtonNames[Button], OffsetX, OffsetY);
	}

	// AI switches of the thumbnail, one per seat. Each switch owns one of the
	// three reserved toggle slots, so no two switches share an id and none of them
	// collides with an avatar or a button.
	if(Input.m_SeatTogglesEnabled)
	{
		for(int Seat = 0; Seat < SeatCount; Seat++)
		{
			if(!Input.m_aSeatToggleVisible[Seat])
				continue;
			float OffsetX = 0.0f, OffsetY = 0.0f;
			CLayout::LobbySeatToggleOffset(Seat, &OffsetX, &OffsetY);
			CVisualTee Tee;
			Tee.m_Id = Input.m_aVisualId[CVisualId::SeatToggle(Seat + 1)];
			Tee.m_Slot = CVisualId::SeatToggle(Seat + 1);
			Tee.m_Role = EVisualRole::BUTTON;
			Tee.m_Seat = Seat;
			Tee.m_RelativeSeat = Seat;
			Tee.m_CardIndex = Seat;
			Tee.m_X = OffsetX;
			Tee.m_Y = OffsetY;
			ClearName(Tee);
			{
				char aSkin[MAX_SKIN_LENGTH];
				FormatButtonSkinName(Input.m_Language, Input.m_aSeatBotChoices[Seat] ? "ai" : "human", aSkin, sizeof(aSkin));
				SetSkin(Tee, aSkin);
			}
			if(Tee.m_Id >= 0)
				Projection.m_Tees.push_back(Tee);
		}
	}

	return Projection;
}

namespace
{
// One card object of the verification room: a candidate or a card of the code.
void AppendVerificationCard(CProjection &Projection, const CProjectionInput &Input, int Slot, EVisualRole Role,
	int Index, const CCard &Card, float X, float Y)
{
	if(Slot < 0 || Slot >= CVisualId::COUNT)
		return;
	if(static_cast<int>(Projection.m_Tees.size()) >= MAX_VISUAL_TEES)
		return;
	const int Id = Input.m_aVisualId[Slot];
	if(Id < 0)
		return;
	CVisualTee Tee;
	Tee.m_Id = Id;
	Tee.m_Slot = Slot;
	Tee.m_Role = Role;
	Tee.m_Seat = -1;
	Tee.m_RelativeSeat = -1;
	Tee.m_CardIndex = Index;
	Tee.m_X = X;
	Tee.m_Y = Y;
	Tee.m_TargetX = 0.0f;
	Tee.m_TargetY = 1.0f;
	// A card is not a person and its face is the label: an empty name keeps the
	// name plate off the art.
	ClearName(Tee);
	char aSkin[MAX_SKIN_LENGTH];
	FormatSkinName(Card, aSkin, sizeof(aSkin));
	SetSkin(Tee, aSkin);
	Tee.m_Score = Index + 1;
	Projection.m_Tees.push_back(Tee);
}

} // namespace

const char *LanguageOptionSkin(int Index)
{
	if(Index == 0)
		return "china";
	if(Index == 1)
		return "united_states";
	return "";
}

const char *LanguageOptionName(int Index)
{
	if(Index == 0)
		return "中文";
	if(Index == 1)
		return "English";
	return "";
}

ELanguage LanguageOptionValue(int Index)
{
	return Index == 0 ? ELanguage::ZH : ELanguage::EN;
}

CProjection BuildLanguageProjection(const CProjectionInput &Input)
{
	// The entry language selection room replaces the whole table for its viewer:
	// two countryball options, left (China, 中文) and right (USA, English). It
	// reads no session state and carries no private data.
	CProjection Projection;
	Projection.m_ViewerSeat = -1;
	Projection.m_PublicOnly = false;
	if(!Input.m_LanguageRoomVisible)
		return Projection;

	for(int Index = 0; Index < CLayout::LANGUAGE_OPTIONS; Index++)
	{
		if(static_cast<int>(Projection.m_Tees.size()) >= MAX_VISUAL_TEES)
			break;
		const int Slot = CVisualId::LanguageOption(Index);
		if(Slot < 0)
			continue;
		const int Id = Input.m_aVisualId[Slot];
		if(Id < 0)
			continue;
		CVisualTee Tee;
		Tee.m_Id = Id;
		Tee.m_Slot = Slot;
		Tee.m_Role = EVisualRole::LANGUAGE_OPTION;
		Tee.m_Seat = -1;
		Tee.m_RelativeSeat = -1;
		Tee.m_CardIndex = Index;
		CLayout::LanguageOptionOffset(Index, &Tee.m_X, &Tee.m_Y);
		Tee.m_TargetX = 0.0f;
		Tee.m_TargetY = 1.0f;
		SetName(Tee, LanguageOptionName(Index));
		SetSkin(Tee, LanguageOptionSkin(Index));
		Tee.m_Country = -1;
		Tee.m_UseCustomColor = 0;
		Tee.m_Score = Index + 1;
		Projection.m_Tees.push_back(Tee);
	}
	return Projection;
}

int HitTestLanguageOption(const CProjectionInput &Input, float TargetX, float TargetY)
{
	if(!Input.m_LanguageRoomVisible)
		return -1;
	for(int Index = 0; Index < CLayout::LANGUAGE_OPTIONS; Index++)
	{
		float OffsetX = 0.0f, OffsetY = 0.0f;
		CLayout::LanguageOptionOffset(Index, &OffsetX, &OffsetY);
		if(length(vec2(TargetX - OffsetX, TargetY - OffsetY)) <= CLayout::BUTTON_HIT_RADIUS)
			return Index;
	}
	return -1;
}

void CEmoticonRoutes::Clear()
{
	m_SpectatorTick = -1;
	for(int Index = 0; Index < CVisualId::SPECTATORS_SHOWN; Index++)
	{
		m_aSpectatorSource[Index] = -1;
		m_aSpectatorVisualId[Index] = -1;
	}
	m_SeatTick = -1;
	m_SeatAvatarTick = -1;
	for(int Seat = 0; Seat < MAX_SEATS; Seat++)
	{
		m_aSeatSource[Seat] = -1;
		m_aSeatVisualId[Seat] = -1;
		m_aSeatAvatarVisualId[Seat] = -1;
	}
}

void CaptureEmoticonRoutes(const CProjection &Projection, const CProjectionInput &Input, const int *pSeatClients, int SeatCount,
	int ServerTick, CEmoticonRoutes *pOut)
{
	if(pOut == nullptr)
		return;
	pOut->Clear();
	for(const CVisualTee &Tee : Projection.m_Tees)
	{
		if(Tee.m_Role == EVisualRole::SPECTATOR_AVATAR)
		{
			if(Tee.m_CardIndex < 0 || Tee.m_CardIndex >= CVisualId::SPECTATORS_SHOWN || Tee.m_Id < 0)
				continue;
			const int Source = Input.m_aSpectators[Tee.m_CardIndex].m_ClientId;
			if(Source < 0 || Source >= MAX_CLIENTS)
				continue;
			pOut->m_aSpectatorSource[Tee.m_CardIndex] = Source;
			pOut->m_aSpectatorVisualId[Tee.m_CardIndex] = Tee.m_Id;
			pOut->m_SpectatorTick = ServerTick;
		}
		else if(Tee.m_Role == EVisualRole::AVATAR || Tee.m_Role == EVisualRole::LOBBY_AVATAR)
		{
			if(Tee.m_Seat < 0 || Tee.m_Seat >= SeatCount || Tee.m_Seat >= MAX_SEATS || Tee.m_Id < 0)
				continue;
			pOut->m_aSeatAvatarVisualId[Tee.m_Seat] = Tee.m_Id;
			pOut->m_SeatAvatarTick = ServerTick;
			if(pSeatClients == nullptr)
				continue;
			const int Source = pSeatClients[Tee.m_Seat];
			if(Source < 0 || Source >= MAX_CLIENTS)
				continue;
			pOut->m_aSeatSource[Tee.m_Seat] = Source;
			pOut->m_aSeatVisualId[Tee.m_Seat] = Tee.m_Id;
			pOut->m_SeatTick = ServerTick;
		}
	}
}

int ResolveSeatEmoticonVisualId(int Seat, bool ReceiverSeesSeats, const CEmoticonRoutes &Routes)
{
	if(!ReceiverSeesSeats || Routes.m_SeatAvatarTick < 0 || Seat < 0 || Seat >= MAX_SEATS)
		return -1;
	return Routes.m_aSeatAvatarVisualId[Seat];
}

CEmoticonRouteResult ResolveEmoticonRoute(int SenderClientId, bool SenderIsSpectator, bool SenderIsSeated, int ReceiverClientId,
	bool ReceiverSeesSpectators, bool ReceiverSeesSeats, bool ReceiverSnapsRealSender, const CEmoticonRoutes &Routes)
{
	CEmoticonRouteResult Result;
	if(SenderClientId < 0 || SenderClientId >= MAX_CLIENTS || ReceiverClientId < 0 || ReceiverClientId >= MAX_CLIENTS)
	{
		Result.m_Action = EEmoticonRouteAction::STOCK;
		return Result;
	}
	// A spectator is checked before the receiver == sender echo: the spectator's
	// own real tee is hidden behind an invisible transparent skin at the table
	// centre, while the visible body for every table viewer (the spectator
	// included) is the mirrored SPECTATOR_AVATAR on the outer arc.
	if(SenderIsSpectator)
	{
		if(!ReceiverSeesSpectators || Routes.m_SpectatorTick < 0)
		{
			Result.m_Action = EEmoticonRouteAction::DROP;
			return Result;
		}
		for(int Index = 0; Index < CVisualId::SPECTATORS_SHOWN; Index++)
		{
			if(Routes.m_aSpectatorSource[Index] == SenderClientId && Routes.m_aSpectatorVisualId[Index] >= 0)
			{
				Result.m_Action = EEmoticonRouteAction::PROJECTED;
				Result.m_VisualId = Routes.m_aSpectatorVisualId[Index];
				return Result;
			}
		}
		Result.m_Action = EEmoticonRouteAction::DROP;
		Result.m_Overflow = true;
		return Result;
	}
	if(ReceiverClientId == SenderClientId)
	{
		Result.m_Action = EEmoticonRouteAction::STOCK;
		return Result;
	}
	if(SenderIsSeated)
	{
		if(!ReceiverSeesSeats || Routes.m_SeatTick < 0)
		{
			Result.m_Action = EEmoticonRouteAction::DROP;
			return Result;
		}
		for(int Seat = 0; Seat < MAX_SEATS; Seat++)
		{
			if(Routes.m_aSeatSource[Seat] == SenderClientId && Routes.m_aSeatVisualId[Seat] >= 0)
			{
				Result.m_Action = EEmoticonRouteAction::PROJECTED;
				Result.m_VisualId = Routes.m_aSeatVisualId[Seat];
				return Result;
			}
		}
		Result.m_Action = EEmoticonRouteAction::DROP;
		return Result;
	}
	if(ReceiverSnapsRealSender)
	{
		Result.m_Action = EEmoticonRouteAction::STOCK;
		return Result;
	}
	Result.m_Action = EEmoticonRouteAction::DROP;
	return Result;
}

CProjection BuildVerificationProjection(const CProjectionInput &Input)
{
	// The verification room replaces the whole table for its viewer: the four
	// cards of the code, the eight candidates and one button. It reads the
	// challenge of that viewer and nothing else, so no hand, no resource entry and
	// no watcher can leak into it.
	CProjection Projection;
	Projection.m_ViewerSeat = -1;
	Projection.m_PublicOnly = false;
	if(!Input.m_VerificationVisible || Input.m_pVerification == nullptr || !Input.m_pVerification->m_Active)
		return Projection;

	const CVerificationChallenge &Challenge = *Input.m_pVerification;

	// The instruction: three sections across the top plus the status line. Each
	// section is a separate tee because a name field holds 15 bytes, which is not
	// enough for the whole sentence in UTF-8. The status line is the fourth text
	// object; it sits beside CONFIRM and is the only line that changes.
	static const char *const s_apPromptEn[] = {"IN ORDER", "CLICK THE", "CARDS"};
	static const char *const s_apPromptZh[] = {"请按顺序", "点击以下", "卡牌"};
	const char *const *pPrompt = Input.m_Language == ELanguage::ZH ? s_apPromptZh : s_apPromptEn;
	constexpr int PromptCount = 3;
	for(int Index = 0; Index < PromptCount; Index++)
	{
		const int Slot = Index == 0 ? CVisualId::VerificationPrompt() : CVisualId::VerificationStatus(Index - 1);
		const float X = CLayout::VERIFICATION_TEXT_STEP_X * (static_cast<float>(Index) - static_cast<float>(PromptCount - 1) * 0.5f);
		AppendTransparentText(Projection, Input, Slot, pPrompt[Index], X, CLayout::VERIFICATION_PROMPT_Y, Index + 1);
	}

	// The status: the first round tells the viewer what to do, a failed attempt
	// says why the cards changed. Both fit one name field.
	const char *pStatus = Challenge.m_Failed ? Text(Input.m_Language, "Wrong code", "验证码错误") :
		Text(Input.m_Language, "Pick in order", "依次选择");
	AppendTransparentText(Projection, Input, CVisualId::VerificationObjective(), pStatus,
		CLayout::VERIFICATION_STATUS_X, CLayout::VERIFICATION_STATUS_Y, PromptCount + 1);

	// The code row. The card identity comes from the authoritative challenge, so
	// the face and the answer can never disagree.
	for(int Index = 0; Index < VERIFICATION_CODE_LENGTH; Index++)
	{
		float X = 0.0f, Y = 0.0f;
		CLayout::VerificationCodeOffset(Index, &X, &Y);
		AppendVerificationCard(Projection, Input, CVisualId::VerificationCodeCard(Index), EVisualRole::CODE_CARD, Index,
			Challenge.m_aCode[Index], X, Y);
	}

	// The candidates. A selected card is lifted exactly as a selected hand card
	// is, and the hit test uses the same offset.
	for(int Index = 0; Index < VERIFICATION_CANDIDATE_COUNT; Index++)
	{
		bool Selected = false;
		for(int Pick = 0; Pick < Challenge.m_SelectionCount; Pick++)
		{
			if(Challenge.m_aSelection[Pick] == Index)
			{
				Selected = true;
				break;
			}
		}
		float X = 0.0f, Y = 0.0f;
		CLayout::VerificationCandidateOffset(Index, Selected, &X, &Y);
		AppendVerificationCard(Projection, Input, CVisualId::VerificationCandidate(Index), EVisualRole::CARD_FACE, Index,
			Challenge.m_aCandidates[Index], X, Y);
	}

	// CONFIRM is the only button. Its position comes from ButtonPosition, so the
	// drawing, the hit test and the acceptance driver agree.
	if(Input.m_aButtons[1] && Input.m_apButtonNames[1] != nullptr)
	{
		float X = 0.0f, Y = 0.0f;
		ButtonPosition(Input, 1, &X, &Y);
		AppendButton(Projection, Input, 1, CVisualId::VerificationConfirm(), Input.m_apButtonNames[1], X, Y);
	}

	return Projection;
}

int HitTestVerificationCandidate(const CProjectionInput &Input, float TargetX, float TargetY)
{
	if(!Input.m_VerificationVisible || Input.m_pVerification == nullptr || !Input.m_pVerification->m_Active)
		return -1;
	const CVerificationChallenge &Challenge = *Input.m_pVerification;
	// The same rule as the own hand: the full drawn square is the target, and the
	// cards are walked from the top layer down. The candidates are laid out in
	// ascending slot order, which is also the order the client draws them in.
	for(int Index = VERIFICATION_CANDIDATE_COUNT - 1; Index >= 0; Index--)
	{
		bool Selected = false;
		for(int Pick = 0; Pick < Challenge.m_SelectionCount; Pick++)
		{
			if(Challenge.m_aSelection[Pick] == Index)
			{
				Selected = true;
				break;
			}
		}
		float X = 0.0f, Y = 0.0f;
		CLayout::VerificationCandidateOffset(Index, Selected, &X, &Y);
		if(std::fabs(TargetX - X) <= CLayout::HAND_HIT_HALF_WIDTH &&
			std::fabs(TargetY - Y) <= CLayout::HAND_HIT_HALF_HEIGHT)
			return Index;
	}
	return -1;
}

int HitTestHandCard(const CProjectionInput &Input, int HandSize, float TargetX, float TargetY)
{
	// A card is hit across its whole drawn square, not across a small circle in
	// the middle of it. The square is 64 units wide and tall, the same size the
	// client gives a projected tee body, so clicking the upper or lower part of
	// a card selects it.
	//
	// Whole squares overlap: the columns are 36 units apart and the rows 56, so
	// neighbouring cards and the two rows share a strip. The client draws the
	// projected objects in ascending client id order, and BuildVisualIdMap hands
	// out ascending ids in slot order, so the higher index is drawn last and is
	// the one the viewer actually sees in the overlap. The search therefore runs
	// from the last card to the first and returns the first square that contains
	// the target: the hit area agrees with the visible top layer, not with the
	// nearest centre, which would select a card hidden under its neighbour.
	const int Visible = std::min(HandSize, std::max(0, Input.m_VisibleHandCards));
	for(int Index = Visible - 1; Index >= 0; Index--)
	{
		const bool Selected = Input.m_pSelected != nullptr && Input.m_pSelected[Index];
		float OffsetX = 0.0f, OffsetY = 0.0f;
		CLayout::HandCardOffset(Index, Selected, &OffsetX, &OffsetY);
		if(std::fabs(TargetX - OffsetX) <= CLayout::HAND_HIT_HALF_WIDTH &&
			std::fabs(TargetY - OffsetY) <= CLayout::HAND_HIT_HALF_HEIGHT)
			return Index;
	}
	return -1;
}

int HitTestButton(const CProjectionInput &Input, float TargetX, float TargetY)
{
	for(int Button = 0; Button < 4; Button++)
	{
		if(!Input.m_aButtons[Button])
			continue;
		float OffsetX = 0.0f, OffsetY = 0.0f;
		ButtonPosition(Input, Button, &OffsetX, &OffsetY);
		if(length(vec2(TargetX - OffsetX, TargetY - OffsetY)) <= CLayout::BUTTON_HIT_RADIUS)
			return Button;
	}
	return -1;
}

int HitTestSeatToggle(const CProjectionInput &Input, int ViewerSeat, int SeatCount, float TargetX, float TargetY)
{
	if(!Input.m_SeatTogglesEnabled || ViewerSeat < 0)
		return -1;
	for(int Relative = 1; Relative < SeatCount; Relative++)
	{
		const int Seat = (ViewerSeat + Relative) % SeatCount;
		if(!Input.m_aSeatToggleVisible[Seat])
			continue;
		float OffsetX = 0.0f, OffsetY = 0.0f;
		CLayout::SeatToggleOffset(Relative, &OffsetX, &OffsetY);
		if(length(vec2(TargetX - OffsetX, TargetY - OffsetY)) <= CLayout::BUTTON_HIT_RADIUS)
			return Seat;
	}
	return -1;
}

int HitTestLobbyToggle(const CProjectionInput &Input, int SeatCount, float TargetX, float TargetY)
{
	if(!Input.m_SeatTogglesEnabled)
		return -1;
	for(int Seat = 0; Seat < SeatCount; Seat++)
	{
		if(!Input.m_aSeatToggleVisible[Seat])
			continue;
		float OffsetX = 0.0f, OffsetY = 0.0f;
		CLayout::LobbySeatToggleOffset(Seat, &OffsetX, &OffsetY);
		if(length(vec2(TargetX - OffsetX, TargetY - OffsetY)) <= CLayout::BUTTON_HIT_RADIUS)
			return Seat;
	}
	return -1;
}

bool HitTestTableLeave(const CProjectionInput &Input, float TargetX, float TargetY)
{
	if(!Input.m_TableLeaveEnabled)
		return false;
	return length(vec2(TargetX - CLayout::TABLE_LEAVE_X, TargetY - CLayout::TABLE_LEAVE_Y)) <= CLayout::BUTTON_HIT_RADIUS;
}

bool HitTestDelegateButton(const CProjectionInput &Input, float TargetX, float TargetY)
{
	if(!Input.m_DelegateButtonEnabled)
		return false;
	return length(vec2(TargetX - CLayout::DELEGATE_BUTTON_X, TargetY - CLayout::DELEGATE_BUTTON_Y)) <= CLayout::BUTTON_HIT_RADIUS;
}

bool HitTestSpectatorLeave(const CProjectionInput &Input, float TargetX, float TargetY)
{
	if(!Input.m_SpectatorView)
		return false;
	return length(vec2(TargetX - CLayout::SPECTATOR_LEAVE_X, TargetY - CLayout::SPECTATOR_LEAVE_Y)) <= CLayout::BUTTON_HIT_RADIUS;
}

int HitTestItemWheelOption(bool IsSpectatorTarget, float TargetX, float TargetY, float CursorX, float CursorY)
{
	for(int Option = 0; Option < CVisualId::ITEM_WHEEL_OPTIONS; Option++)
	{
		float OffsetX = 0.0f, OffsetY = 0.0f;
		CLayout::ItemWheelOptionOffset(IsSpectatorTarget, TargetX, TargetY, Option, &OffsetX, &OffsetY);
		if(length(vec2(CursorX - OffsetX, CursorY - OffsetY)) <= CLayout::ITEM_OPTION_HIT_RADIUS)
			return Option;
	}
	return -1;
}

void ApplyDelegatedSkinOverride(CVisualIdentity &Identity, bool Delegated)
{
	if(!Delegated || !Identity.m_Valid)
		return;
	str_copy(Identity.m_aSkin, DELEGATED_PLAYER_SKIN, sizeof(Identity.m_aSkin));
	Identity.m_UseCustomColor = 0;
	Identity.m_ColorBody = 0;
	Identity.m_ColorFeet = 0;
}

const char *LocalProjectionSkin(bool IsOwnSpectator, bool IsDelegatedSeat, const char *pOriginal)
{
	// The fully transparent skin exists for exactly this: it is loaded by every
	// client that loads the Dou Dizhu set, and it hides the body without touching
	// a single setting of the player.
	if(IsOwnSpectator)
		return "ddz1_transparent";
	if(IsDelegatedSeat)
		return DELEGATED_PLAYER_SKIN;
	return pOriginal != nullptr && pOriginal[0] != '\0' ? pOriginal : "default";
}

const char *LocalProjectionSkin(bool IsOwnSpectator, const char *pOriginal)
{
	return LocalProjectionSkin(IsOwnSpectator, false, pOriginal);
}

const char *BotIdentityName(EBotLevel Level)
{
	switch(Level)
	{
	case EBotLevel::BASIC: return "AI 新手";
	case EBotLevel::ADVANCED: return "AI 高手";
	case EBotLevel::EXPERT: return "AI 老千";
	default: return "AI 新手";
	}
}

CVisualIdentity ServerDrivenIdentity(int Seat, EBotLevel Level)
{
	// The identity of a seat the server plays at the level that actually drives
	// it. It replaces any identity the seat had while a human held it, so a
	// handoff reads as an AI player both at the table and in the lobby thumbnail.
	// The table itself is fixed at three seats; MAX_SEATS is only the storage
	// capacity of the seat array, and only the real seats can be played by the
	// server. A seat outside that range has no identity at all.
	CVisualIdentity Identity;
	if(Seat < 0 || Seat >= TABLE_SEATS)
		return Identity;
	Identity.m_Valid = true;
	str_copy(Identity.m_aName, BotIdentityName(Level), sizeof(Identity.m_aName));
	str_copy(Identity.m_aSkin, "default", sizeof(Identity.m_aSkin));
	Identity.m_Country = -1;
	return Identity;
}

CVisualIdentity ServerDrivenIdentity(int Seat)
{
	return ServerDrivenIdentity(Seat, EBotLevel::BASIC);
}

int ProjectedCharacterFlags()
{
	// Projected tees are visual UI objects, not physical players. Disabling
	// collision and weapon/hook hit flags keeps the DDNet client's prediction
	// from colliding with buttons, resource skins or lobby avatars while the
	// local tee walks and hooks around the room. CHARACTERFLAG_SOLO and
	// CHARACTERFLAG_MOVEMENTS_DISABLED stay off because they would render
	// cards and buttons translucent or frozen.
	return CHARACTERFLAG_COLLISION_DISABLED | CHARACTERFLAG_HOOK_HIT_DISABLED |
		CHARACTERFLAG_HAMMER_HIT_DISABLED | CHARACTERFLAG_GRENADE_HIT_DISABLED |
		CHARACTERFLAG_SHOTGUN_HIT_DISABLED | CHARACTERFLAG_LASER_HIT_DISABLED;
}

} // namespace doudizhu
