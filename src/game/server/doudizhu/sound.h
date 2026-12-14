#ifndef GAME_SERVER_DOUDIZHU_SOUND_H
#define GAME_SERVER_DOUDIZHU_SOUND_H

#include "rules.h"
#include "session.h"

// The audio of the table is a fixed list of sounds embedded in the map, not a
// directory of files: `make_map.py` writes one `MAPITEMTYPE_SOUND` item per
// entry below, in exactly this order, and the client loads them into
// `CMapSounds` when the map is loaded. The order is therefore the protocol
// between the generator and the controller, and both sides are checked against
// this header by `tools/doudizhu/test_audio.py`.
//
// Every entry is rendered offline by `tools/doudizhu/generate_audio.py` into
// `data/sounds/doudizhu/<name>.opus`. The six BGM entries are additionally
// placed as looping `LAYERTYPE_SOUNDS` sources in the room they belong to, so a
// player hears the music of the room they are standing in without the server
// sending a single packet; the other entries are event sounds the controller
// triggers with `Sv_MapSoundGlobal`.
//
// The six BGM entries are two sets of three: `BGM_*` is the electronic remix of
// a room, `BGM_*_MIDI` is a classic General MIDI arrangement of the same room.
// Each room carries both, and the map fades between them on a 90 second cycle
// with the `m_SoundEnv` of the sound sources, so the music rotates without the
// controller sending anything and without a second sound layer per track.
namespace doudizhu
{
enum class ESound : int
{
	BGM_CALM = 0,
	BGM_LOBBY,
	BGM_TABLE,
	BGM_CALM_MIDI,
	BGM_LOBBY_MIDI,
	BGM_TABLE_MIDI,
	UI_CLICK,
	CARD_SELECT,
	CARD_DESELECT,
	UI_INVALID,
	ROOM_READY,
	SEAT_JOIN,
	SEAT_LEAVE,
	DEAL_SHUFFLE,
	BID_1,
	BID_2,
	BID_3,
	BID_PASS,
	ROB_LANDLORD,
	DOUBLE_STAKE,
	PLAY_CARD,
	PLAY_PASS,
	PLAY_STRAIGHT,
	PLAY_AIRPLANE,
	PLAY_BOMB,
	PLAY_ROCKET,
	TURN_YOURS,
	TIMER_TICK,
	SPRING_ACCENT,
	RESULT_WIN,
	RESULT_LOSE,
	COUNT,
};

// Number of sounds the map has to embed. Kept as an int so a range check does
// not have to cast on every call.
inline constexpr int NUM_SOUNDS = static_cast<int>(ESound::COUNT);

// The file name stem and the name the sound is embedded under. The map
// generator writes `<name>.opus` under `data/sounds/doudizhu`, and the sound
// item carries this string, so a mismatch is visible in both the archive and
// the client console.
inline constexpr const char *SoundName(ESound Sound)
{
	switch(Sound)
	{
	case ESound::BGM_CALM: return "bgm_calm";
	case ESound::BGM_LOBBY: return "bgm_lobby";
	case ESound::BGM_TABLE: return "bgm_table";
	case ESound::BGM_CALM_MIDI: return "bgm_calm_midi";
	case ESound::BGM_LOBBY_MIDI: return "bgm_lobby_midi";
	case ESound::BGM_TABLE_MIDI: return "bgm_table_midi";
	case ESound::UI_CLICK: return "ui_click";
	case ESound::CARD_SELECT: return "card_select";
	case ESound::CARD_DESELECT: return "card_deselect";
	case ESound::UI_INVALID: return "ui_invalid";
	case ESound::ROOM_READY: return "room_ready";
	case ESound::SEAT_JOIN: return "seat_join";
	case ESound::SEAT_LEAVE: return "seat_leave";
	case ESound::DEAL_SHUFFLE: return "deal_shuffle";
	case ESound::BID_1: return "bid_1";
	case ESound::BID_2: return "bid_2";
	case ESound::BID_3: return "bid_3";
	case ESound::BID_PASS: return "bid_pass";
	case ESound::ROB_LANDLORD: return "rob_landlord";
	case ESound::DOUBLE_STAKE: return "double_stake";
	case ESound::PLAY_CARD: return "play_card";
	case ESound::PLAY_PASS: return "play_pass";
	case ESound::PLAY_STRAIGHT: return "play_straight";
	case ESound::PLAY_AIRPLANE: return "play_airplane";
	case ESound::PLAY_BOMB: return "play_bomb";
	case ESound::PLAY_ROCKET: return "play_rocket";
	case ESound::TURN_YOURS: return "turn_yours";
	case ESound::TIMER_TICK: return "timer_tick";
	case ESound::SPRING_ACCENT: return "spring_accent";
	case ESound::RESULT_WIN: return "result_win";
	case ESound::RESULT_LOSE: return "result_lose";
	case ESound::COUNT:
	default:
		return "";
	}
}

// The cue of one card play. A bomb and a rocket are their own cue because they
// are the only plays that change the stake; a straight and an airplane get a
// longer sweep so a five card play does not sound like a single.
inline ESound SoundForPlay(ECombination Combo)
{
	switch(Combo)
	{
	case COMBO_ROCKET: return ESound::PLAY_ROCKET;
	case COMBO_BOMB: return ESound::PLAY_BOMB;
	case COMBO_AIRPLANE:
	case COMBO_AIRPLANE_SINGLE:
	case COMBO_AIRPLANE_PAIR:
		return ESound::PLAY_AIRPLANE;
	case COMBO_STRAIGHT:
	case COMBO_PAIR_STRAIGHT:
		return ESound::PLAY_STRAIGHT;
	case COMBO_INVALID:
		// A play that cannot be recognized is rejected by the session before it
		// is recorded, so this is only reachable if a caller feeds a record it
		// built itself. The rejection cue is the least misleading answer.
		return ESound::UI_INVALID;
	default:
		return ESound::PLAY_CARD;
	}
}

// The cue of one applied action, mirroring `CActionRecord` in the same order the
// session records it. Returns -1 for an action that has no cue, so a caller can
// skip it without a second switch.
inline int SoundForAction(const CActionRecord &Record)
{
	switch(Record.m_Type)
	{
	case EActionType::BID:
		if(Record.m_Value <= 0)
			return static_cast<int>(ESound::BID_PASS);
		if(Record.m_Value == 1)
			return static_cast<int>(ESound::BID_1);
		if(Record.m_Value == 2)
			return static_cast<int>(ESound::BID_2);
		return static_cast<int>(ESound::BID_3);
	case EActionType::ROB:
		return static_cast<int>(ESound::ROB_LANDLORD);
	case EActionType::DECLINE_ROB:
		return static_cast<int>(ESound::BID_PASS);
	case EActionType::REVEAL:
	case EActionType::DOUBLE:
		return static_cast<int>(ESound::DOUBLE_STAKE);
	case EActionType::PASS:
		return static_cast<int>(ESound::PLAY_PASS);
	case EActionType::PLAY:
		return static_cast<int>(SoundForPlay(EvaluatePlay(Record.m_Cards).m_Combination));
	case EActionType::READY:
	default:
		return -1;
	}
}

// The result cue of one seat. A farmer wins when the landlord loses, so the two
// sides are decided by whether this seat is the landlord and who won, not by
// whether the seat happens to hold the winning seat number.
inline ESound SoundForSeatSettlement(const CSettleResult &Result, int Seat)
{
	const bool IsLandlord = Seat >= 0 && Seat == Result.m_LandlordSeat;
	const bool Won = Result.m_Valid && (IsLandlord == Result.m_LandlordWon);
	return Won ? ESound::RESULT_WIN : ESound::RESULT_LOSE;
}

// True for the six background tracks, the three remix loops and their three
// General MIDI counterparts. The map generator uses this to decide which sound
// items also get a looping room source.
inline constexpr bool IsBackgroundTrack(ESound Sound)
{
	return Sound == ESound::BGM_CALM || Sound == ESound::BGM_LOBBY || Sound == ESound::BGM_TABLE ||
	       Sound == ESound::BGM_CALM_MIDI || Sound == ESound::BGM_LOBBY_MIDI || Sound == ESound::BGM_TABLE_MIDI;
}

} // namespace doudizhu

#endif // GAME_SERVER_DOUDIZHU_SOUND_H
