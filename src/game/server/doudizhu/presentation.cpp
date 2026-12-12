#include "presentation.h"

#include <base/log.h>
#include <base/str.h>
#include <base/vmath.h>

#include <algorithm>
#include <cmath>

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
	str_format(aSkin, sizeof(aSkin), "ddz1_button_%s", pLabel != nullptr ? pLabel : "?");
	for(char *pChar = aSkin; *pChar != '\0'; pChar++)
	{
		if(*pChar >= 'A' && *pChar <= 'Z')
			*pChar = static_cast<char>(*pChar - 'A' + 'a');
	}
	SetSkin(Tee, aSkin);
	Tee.m_Score = Button + 1;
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
		return true;
	case EVisualRole::HINT:
		// The hint is the one non person object with a readable name: it is the
		// text that tells the viewer which key commits a selection.
		return true;
	default:
		return false;
	}
}

void BuildVisualIdMap(const bool *pReserved, int ViewerClientId, int *pOutMap)
{
	int Next = 0;
	for(int Id = 0; Id < MAX_CLIENTS && Next < CVisualId::COUNT; Id++)
	{
		const bool Reserved = Id == ViewerClientId || (pReserved != nullptr && pReserved[Id]);
		if(Reserved)
			continue;
		pOutMap[Next++] = Id;
	}
	// Running out of ids is possible on a nearly full server. The slots are
	// ordered by importance, so the ones left unassigned are the opponent card
	// backs, which BuildProjection then leaves out.
	for(; Next < CVisualId::COUNT; Next++)
		pOutMap[Next] = -1;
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

void CLayout::ButtonOffset(int Button, float *pX, float *pY)
{
	// Buttons are centered around the viewer, so a single slot sits on the
	// vertical axis and two slots straddle it.
	const float Center = (3.0f - 1.0f) * 0.5f;
	*pX = (static_cast<float>(Button) - Center) * BUTTON_SPACING;
	*pY = BUTTON_Y;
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
	*pX = SeatX;
	*pY = SeatY + SEAT_TOGGLE_OFFSET_Y;
}

void CLayout::OpponentBackOffset(int RelativeSeat, int Index, int Count, float *pX, float *pY)
{
	// Two rows under the opponent, so a full twenty card hand stays a compact
	// block instead of a line wider than the visible table.
	constexpr int ROW_CARDS = 10;
	constexpr float STEP_X = 30.0f;
	constexpr float ROW_STEP_Y = 34.0f;
	const int Row = Index / ROW_CARDS;
	const int Col = Index % ROW_CARDS;
	const int InThisRow = std::max(1, std::min(ROW_CARDS, Count - Row * ROW_CARDS));

	float SeatX = 0.0f, SeatY = 0.0f;
	SeatOffset(RelativeSeat, &SeatX, &SeatY);
	*pX = SeatX + (static_cast<float>(Col) - (static_cast<float>(InThisRow) - 1.0f) * 0.5f) * STEP_X;
	// Kept tight under the seat: the centred play row sits below these rows, so
	// the two never overlap even for a full hand.
	*pY = SeatY + 40.0f + static_cast<float>(Row) * ROW_STEP_Y;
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
		Tee.m_Score = Session.Seat(Seat).m_Score;

		// Eyes: the authoritative look target is a seat, projected through the
		// same rotation, so "A looks at B" stays "A looks at B" for every viewer.
		int LookSeat = -1;
		if(Input.m_pLookTargetSeat != nullptr)
			LookSeat = Input.m_pLookTargetSeat[Seat];
		float TargetX = 0.0f, TargetY = 1.0f;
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
			// Opponent hand: one back per held card. The exact hand size is public
			// in Dou Dizhu, so this reveals nothing.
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
				Tee.m_Role = EVisualRole::CARD_BACK;
				Tee.m_Seat = Seat;
				Tee.m_RelativeSeat = Relative;
				Tee.m_CardIndex = Index;
				Tee.m_X = FinalX;
				Tee.m_Y = FinalY;
				ClearName(Tee);
				SetSkin(Tee, "ddz1_back");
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

	// Buttons are only usable by a seated viewer. A spectator sees no button
	// here; its leave button is added by BuildSpectatorButtons.
	for(int Button = 0; Button < 4; Button++)
	{
		if(!Input.m_aButtons[Button])
			continue;
		if(static_cast<int>(Projection.m_Tees.size()) >= MAX_VISUAL_TEES)
			break;

		float OffsetX = 0.0f, OffsetY = 0.0f;
		CLayout::ButtonOffset(Button, &OffsetX, &OffsetY);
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
			SetSkin(Tee, Input.m_aSeatBotChoices[Seat] ? "ddz1_button_ai" : "ddz1_button_human");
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
		SetName(Tee, "SPACE / CLICK");
		SetSkin(Tee, "default");
		if(Tee.m_Id >= 0)
			Projection.m_Tees.push_back(Tee);
	}

	return Projection;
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

	const int Visible = std::clamp(Input.m_ResourceVisible, 0, RESOURCE_SKIN_COUNT);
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
		CLayout::ResourceSkinOffset(Index, RESOURCE_SKIN_COUNT, &FinalX, &FinalY);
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
		SetSkin(Tee, ResourceSkinName(Index));
		Tee.m_Score = Index + 1;
		Projection.m_Tees.push_back(Tee);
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
			SetSkin(Tee, Input.m_aSeatBotChoices[Seat] ? "ddz1_button_ai" : "ddz1_button_human");
			if(Tee.m_Id >= 0)
				Projection.m_Tees.push_back(Tee);
		}
	}

	return Projection;
}

int HitTestHandCard(const CProjectionInput &Input, int HandSize, float TargetX, float TargetY)
{
	// Nearest card wins. Returning the first card inside the radius would pick a
	// neighbour whenever two hit circles overlap, which they now can because the
	// column step shrank to fit twenty cards.
	const int Visible = std::min(HandSize, std::max(0, Input.m_VisibleHandCards));
	int Best = -1;
	float BestDistance = CLayout::HAND_HIT_RADIUS;
	for(int Index = 0; Index < Visible; Index++)
	{
		const bool Selected = Input.m_pSelected != nullptr && Input.m_pSelected[Index];
		float OffsetX = 0.0f, OffsetY = 0.0f;
		CLayout::HandCardOffset(Index, Selected, &OffsetX, &OffsetY);
		const float Distance = length(vec2(TargetX - OffsetX, TargetY - OffsetY));
		if(Distance <= BestDistance)
		{
			BestDistance = Distance;
			Best = Index;
		}
	}
	return Best;
}

int HitTestButton(const CProjectionInput &Input, float TargetX, float TargetY)
{
	for(int Button = 0; Button < 4; Button++)
	{
		if(!Input.m_aButtons[Button])
			continue;
		float OffsetX = 0.0f, OffsetY = 0.0f;
		CLayout::ButtonOffset(Button, &OffsetX, &OffsetY);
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

} // namespace doudizhu
