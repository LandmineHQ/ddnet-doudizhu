#ifndef GAME_SERVER_GAMEMODES_DOUDIZHU_H
#define GAME_SERVER_GAMEMODES_DOUDIZHU_H

#include <game/server/doudizhu/bot.h>
#include <game/server/doudizhu/bot_social.h>
#include <game/server/doudizhu/cards.h>
#include <game/server/doudizhu/display.h>
#include <game/server/doudizhu/input.h>
#include <game/server/doudizhu/interaction.h>
#include <game/server/doudizhu/item_projectile.h>
#include <game/server/doudizhu/points.h>
#include <game/server/doudizhu/presentation.h>
#include <game/server/doudizhu/regions.h>
#include <game/server/doudizhu/resources.h>
#include <game/server/doudizhu/session.h>
#include <game/server/doudizhu/sound.h>
#include <game/server/doudizhu/verification.h>
#include <game/server/gamecontroller.h>

#include <memory>
#include <vector>

class CGameContext;
class CPlayer;
class CCharacter;
class CReadyHeartEntity;

// What one connected client is looking at. The flow decides the region, the
// projection and which input path the client gets; the session's seat is a
// separate fact, because a client keeps its flow while the table runs.
enum class EClientFlow : unsigned char
{
	// In the resource room, either waiting for LOAD or watching the list fill.
	RESOURCE = 0,
	// In the lobby, next to the thumbnail table.
	LOBBY,
	// Watching the running table without holding a seat.
	SPECTATOR,
	// Answering the card code between the resource list and the lobby.
	VERIFICATION,
	// Holding a seat of the table.
	SEATED,
	// Choosing the interface language in the entry language selection room.
	LANGUAGE,
};

class CGameControllerDouDizhu : public IGameController
{
public:
	CGameControllerDouDizhu(class CGameContext *pGameServer);
	~CGameControllerDouDizhu() override;

	void Tick() override;
	void Snap(int SnappingClient) override;
	int SnapPlayerScore(int SnappingClient, CPlayer *pPlayer) override;

	bool CanSpawn(int Team, vec2 *pOutPos, int ClientId) override;
	int GetAutoTeam(int NotThisId) override;
	bool CanJoinTeam(int Team, int NotThisId, char *pErrorReason, int ErrorReasonSize) override;
	void OnPlayerConnect(CPlayer *pPlayer) override;
	void OnPlayerDisconnect(CPlayer *pPlayer, const char *pReason) override;
	void OnCharacterSpawn(CCharacter *pChr) override;
	void OnReset() override;
	// The kill key means "leave the seat" while the lobby flow is active.
	// Returning true consumes the kill, so the character is not destroyed and
	// respawned: the controller moves it to the lobby itself.
	bool OnPlayerKill(CPlayer *pPlayer, int Weapon) override;

	// Snapshot hooks. SnapPlayer always forwards the stock player object so every
	// real player, including a client still in the card code room, stays in the
	// scoreboard. Projected objects carry TEAM_BLUE so they enter neither its
	// player list nor its spectator list. SnapCharacter still suppresses foreign
	// characters outside the viewer's walkable room, so other people at a table
	// are represented only by the projected avatars.
	bool SnapPlayer(int SnappingClient, CPlayer *pPlayer) const override;
	bool SnapCharacter(int SnappingClient, CCharacter *pCharacter) const override;
	// True when ClientId really stands in the walkable room Flow describes: a
	// supported 0.6 client that is in game, on a playing team and in that flow.
	bool IsWalkableRoomClient(int ClientId, EClientFlow Flow) const;
	// True when OtherClientId is one of the peers ViewerClientId may see in its
	// own walkable room, i.e. inside the id budget of that room.
	bool IsVisibleRoomPeer(int ViewerClientId, int OtherClientId) const;

	// Snapshot value hooks.
	void ModifyCharacterSnapshot(int SnappingClient, CCharacter *pCharacter, CNetObj_Character *pStock, CNetObj_DDNetCharacter *pDDNet) override;
	void ModifyClientInfoSnapshot(int SnappingClient, CPlayer *pPlayer, CNetObj_ClientInfo *pInfo) override;
	int GameInfoFlags2() const override;
	// The score board of this game type shows beans, not a race time. The stock
	// game info always sets GAMEINFOFLAG_TIMESCORE, which makes the client render
	// every score as a time, so the flag has to be withheld here.
	bool ScoreUsesTime() const override { return false; }
	// Real names are part of the composition now: avatars and the chat stand-ins
	// carry them, so the cached client info must stay in sync like in any other
	// game type.
	bool HidesClientNames() const override { return false; }

	// Raw input interception. Returns true when the controller consumed the
	// input, in which case the caller must not forward it to the character.
	bool HandleDirectInput(int ClientId, CNetObj_PlayerInput *pInput) override;
	// Clears the fields of a packet that the view must not act on. Movement and
	// jump survive in the resource room and the lobby; the table and the
	// spectator view lose them as well. Returns true when the packet changed.
	bool FilterPlayerInput(int ClientId, CNetObj_PlayerInput *pInput) override;

	// A player who watches the table reads `/points` to check beans and rank.
	// The line is consumed here and never becomes chat.
	bool HandleChatCommand(int ClientId, const char *pText) override;
	// The default vote menu offers a language entry and an unstuck entry. Both are
	// personal actions: they are applied to the caller here and never open a
	// ballot, so the caller is not blocked by a running vote or by the vote delay.
	bool HandleVoteOption(int ClientId, const char *pCommand) override;
	// The built in default strings are bilingual, which the server cannot split
	// per receiver. A Dou Dizhu deployment that still uses them gets a single
	// language variant; a customised string is returned untouched.
	const char *MotdForClient(int ClientId) const override;
	const char *WelcomeForClient(int ClientId) const override;

	// Routes chat of a real client through a per receiver stand-in when a
	// receiver does not snap the real speaker. Real players now keep their stock
	// player object, so this normally declines and the stock broadcast serves
	// every receiver; the hook stays for any receiver that suppresses a speaker.
	// Returns true when the message was queued and must not be broadcast by the
	// stock path.
	bool RouteChat(int ChatterClientId, int Team, const char *pText, int VersionFlags) override;
	// Routes the emoticon of a spectator through the id its avatar was projected
	// with. The stock message names a client id, so without this the bubble of a
	// watcher would be attached to an id that this receiver does not render.
	bool RouteEmoticon(int ChatterClientId, int Emoticon, int TargetClientId) override;
	// Snapshot of the session for tests and for the acceptance scaffolding.
	const doudizhu::CTableSession &Session() const { return m_Session; }
	// Viewer-relative world position of one seat's ready heart. Returns false
	// when the table is not in LOBBY, the seat is not ready, or the viewer's
	// flow does not project ready hearts.
	bool ReadyHeartPositionForViewer(int ClientId, int Seat, vec2 *pOut) const;
	bool ItemPositionForViewer(int ClientId, int FromSeat, int FromSpectatorSlot, int ToSeat, int ToSpectatorSlot,
		float Elapsed, float Duration, vec2 *pOut) const;
	void ItemImpact(int FromSeat, int FromSpectatorSlot, int ToSeat, int ToSpectatorSlot);

private:
	doudizhu::CTableSession m_Session;
	doudizhu::CProjectionInput m_ProjectionInput;
	// Per connection loading state. Survives respawn, settlement and a map
	// reset; cleared on disconnect.
	doudizhu::CResourceRoom m_ResourceRoom;
	// Per connection card code between the resource list and the lobby. Its
	// random stream is private per client, so retrying the code never advances
	// the deal stream of the session.
	doudizhu::CVerificationRoom m_VerificationRoom;
	// Flow and region per client. SetFlow writes both, so the two can never
	// disagree, and RefreshFlow is the single place that reconciles them with the
	// facts that decide a flow: a seat, the loading state and the spectator flag.
	EClientFlow m_aFlow[MAX_CLIENTS] = {};
	doudizhu::ERegion m_aRegion[MAX_CLIENTS] = {};
	// Where the client stood before it started spectating. Restored on leave.
	doudizhu::ERegion m_aSpectateReturn[MAX_CLIENTS] = {};
	// Language of the mod's own texts per connection. The initial value is
	// inferred from the reported country; the entry language selection room (or
	// the F3 vote menu) sets the manual choice, which is kept across a map reset.
	// Cleared on disconnect, so a reused client id does not inherit the previous
	// player's choice.
	doudizhu::ELanguage m_aLanguage[MAX_CLIENTS] = {};
	bool m_aLanguageOverride[MAX_CLIENTS] = {};
	// True once the client has chosen a language in the entry room (by clicking
	// a countryball or using the vote menu while still there). The flow stays in
	// LANGUAGE until this is set.
	bool m_aLanguageChosen[MAX_CLIENTS] = {};
	// Next server tick the language broadcast prompt is due for a client still
	// in the language selection room.
	int m_aNextLanguageBroadcastTick[MAX_CLIENTS] = {};

	// Language of one connection: the manual choice when there is one,
	// otherwise what the country it reported implies right now.
	doudizhu::ELanguage LanguageFor(int ClientId) const;
	// Sends one line in the language of the receiver. The English text is the
	// server log wording; only the player facing copy is translated.
	void SayLang(int ClientId, const char *pEnglish, const char *pChinese);
	// Switches one connection to a language and marks the choice as manual. The
	// confirmation is a system whisper, so a switch from the vote menu and one
	// from the language selection room look the same to the player.
	void SetLanguage(int ClientId, doudizhu::ELanguage Language);
	// Sends the language selection broadcast prompt to one client still in the
	// entry language room, paced by m_aNextLanguageBroadcastTick.
	void SendLanguageBroadcast(int ClientId);
	// Advances a client out of the entry language room once its language is set:
	// to the resource room when it is enabled, otherwise straight to the lobby.
	void CompleteLanguageSelection(int ClientId);
	// Puts one connection back into the state it had before it joined: seat
	// released or handed to the server, rooms, gestures and per client caches
	// cleared, then the resource room from the start. The bean cache, the write
	// queue and the hand identity are not touched, so no settlement is lost and
	// no name changes owner.
	void ResetClientFlow(int ClientId);
	// Automatic ready countdown of a seat. The tick is the one the client took the
	// seat at, the index is the next reminder of the fixed timetable
	// (30, 20, 10, 5, 4, 3, 2, 1 seconds remaining), and -1 in the tick means no
	// countdown is running.
	int m_aReadyStartTick[doudizhu::MAX_SEATS] = {-1, -1, -1, -1};
	int m_aReadyReminder[doudizhu::MAX_SEATS] = {};
	void StartAutoReady(int Seat);
	void CancelAutoReady(int Seat);
	void TickAutoReady();

	// Display identity per seat, refreshed from the real client while it holds
	// the seat and replaced by a generated AI identity once the server drives it.
	doudizhu::CVisualIdentity m_aSeatIdentity[doudizhu::MAX_SEATS];

	// Client the current projection input is being built for.
	int m_ProjectionClientId = -1;
	// Server side bean points of every player, keyed by the exact name the server
	// reported. The table score is the live total of this cache; the database is
	// only read for a new binding and written once per settled hand.
	std::unique_ptr<doudizhu::CPoints> m_Points;
	// Owner of each seat at the moment its hand was dealt. A seat can be handed to
	// the server or taken by another client before the hand settles, so the name
	// that earned the delta has to be captured when the hand starts.
	char m_aSeatOwnerName[doudizhu::MAX_SEATS][MAX_NAME_LENGTH] = {};
	int m_aSeatOwnerClient[doudizhu::MAX_SEATS] = {-1, -1, -1, -1};
	// Beans of each seat as the projection shows them, refreshed before every
	// snapshot. A seat whose owner is gone keeps the value of that name.
	int64_t m_aSeatPoints[doudizhu::MAX_SEATS] = {};
	// Eye emote of each seat as the projection shows it, refreshed before every
	// snapshot from the seat holder's character.
	int m_aSeatEmotes[doudizhu::MAX_SEATS] = {EMOTE_NORMAL, EMOTE_NORMAL, EMOTE_NORMAL, EMOTE_NORMAL};
	// Identity of the current hand, assigned when it is dealt and kept until it was
	// submitted. `m_aSubmittedHandId` names the hand the write queue already holds,
	// so a settlement is never enqueued twice.
	char m_aHandId[65] = "";
	char m_aSubmittedHandId[65] = "";
	// Copy of the settlement of the hand named by `m_aHandId`. The session keeps
	// its own settle result only until the next hand is dealt, so reading the
	// session again after a lobby that already started the next hand would
	// silently lose a hand the write queue had not accepted yet.
	bool m_HandSettled = false;
	doudizhu::CSettleResult m_HandSettle;
	// Eligibility for the post-hand sparkle trail. It belongs to the current
	// connection (client id), never to a name and never to the database. Only
	// the winning side of the last settled hand keeps it; it is cleared when the
	// next hand starts, on disconnect, on leaving the seat and on a map reset.
	bool m_aVictoryTrailEligible[MAX_CLIENTS] = {};
	doudizhu::ERegion m_ProjectionRegion = doudizhu::ERegion::LOBBY;
	// Per seat aim target seat, or -1 when looking at own cards.
	int m_aLookTargetSeat[doudizhu::MAX_SEATS] = {-1, -1, -1, -1};
	// Per seat continuous aim point in that seat's viewer-relative table frame.
	doudizhu::CSeatLookTarget m_aLookTarget[doudizhu::MAX_SEATS] = {};
	// Selected hand cards per seat.
	bool m_aSelected[doudizhu::MAX_SEATS][doudizhu::MAX_HAND_CARDS] = {};
	int m_aSelectedCount[doudizhu::MAX_SEATS] = {};
	int m_LastInputTick[MAX_CLIENTS] = {};
	CNetObj_PlayerInput m_aLastInput[MAX_CLIENTS] = {};
	// Audio progress of the running session, so a cue fires exactly once per
	// transition instead of once per tick. The hand index is what makes the
	// counters restart when a new hand is dealt, and the action count is the
	// cursor into the public action history.
	int m_AudioHandIndex = -1;
	int m_AudioActionCount = 0;
	// Session state and acting seat observed at the previous audio pass.
	int m_AudioState = -1;
	int m_AudioActingSeat = -1;
	// Landlord observed at the previous audio pass, -1 before one was crowned.
	int m_AudioLandlordSeat = -1;
	// Last whole second of the turn clock that was already announced.
	int m_AudioLastTimerSec = -1;
	// Pending win/lose stinger of a settled hand: 0 when nothing is scheduled,
	// otherwise the server tick at which the per seat cue is sent. The delay
	// exists so the fanfare of a hand that ended on a bomb does not overlap the
	// bomb itself.
	int m_AudioSettleCuePending = 0;
	int m_AudioSettleCueTick = 0;
	// True once the result cue of the current hand has been sent.
	bool m_AudioSettleCueSent = false;
	// Server tick of the last card selection cue per client. A drag crosses one
	// card per tick, so the cue is throttled to avoid a machine gun of clicks
	// while the mouse sweeps the hand.
	int m_aLastCardSelectSoundTick[MAX_CLIENTS] = {};
	// Last value a `doudizhu-test` run reported for this client. -1 means nothing
	// reported yet, so the first observed state is logged as well.
	int m_aLastLoggedAfk[MAX_CLIENTS];
	// A view change completes the current mouse gesture instead of repeating it:
	// settlement must not turn a held Fire into JOIN. See CInputClickGate.
	CInputClickGate m_aInputClickGate[MAX_CLIENTS];
	// The same guard for the boolean confirm key.
	CInputHoldGate m_aInputHoldGate[MAX_CLIENTS];
	// True while chat, menu or scoreboard focus suppresses table input. Entering
	// UI focus re-arms both gates once and suppresses Observe() until focus
	// returns, so UI clicks or the Enter key used to close chat are dropped.
	bool m_aUiFocusHeld[MAX_CLIENTS] = {};
	// Network id per logical projection slot for the viewer being built.
	int m_aVisualId[doudizhu::CVisualId::COUNT] = {};
	// Per viewer, the projected ids that represent people in the last snapshot
	// sent to that viewer: the listed spectators of the table views and the seat
	// avatars of the table or lobby view. The emoticon route reads this, because a
	// message can only name one id and a speaker may be projected under a
	// different id for every receiver.
	doudizhu::CEmoticonRoutes m_aEmoticonRoutes[MAX_CLIENTS] = {};
	// True for every id that must stay free for this viewer: the viewer itself
	// and any object still sent through the stock player path.
	bool m_aClientOccupied[MAX_CLIENTS] = {};
	// Chat stand-in id per viewer and slot, refreshed on every snapshot. The
	// chat queue reads it when a message is due, so the id always belongs to a
	// snapshot the receiver has just been sent.
	int m_aChatHeadId[MAX_CLIENTS][doudizhu::CVisualId::CHAT_HEADS] = {};
	// Server tick a viewer was last sent the stand-in identity of a slot, or -1
	// while it has not been sent since the slot was assigned. A line waits for
	// this to be set, so the identity snapshot always precedes the message.
	int m_aChatHeadTick[MAX_CLIENTS][doudizhu::CVisualId::CHAT_HEADS] = {};
	// Sequence of the line the slot currently shows. A slot is reused by later
	// lines, so the tick above is only valid for this sequence: a newer line has
	// to be snapped again before its message may use the slot.
	int m_aChatHeadSequence[MAX_CLIENTS][doudizhu::CVisualId::CHAT_HEADS] = {};
	// Freeze countdown window per seat, in server ticks.
	int m_aFreezeStart[doudizhu::MAX_SEATS] = {};
	int m_aFreezeEnd[doudizhu::MAX_SEATS] = {};
	// Client ids whose fire button is currently held.
	bool m_aFireHeld[MAX_CLIENTS] = {};
	// Remembers the fire counter seen by the room input path so a UI button
	// click never turns into a hammer or gun shot on press or release.
	CRoomFireFilter m_aRoomFireFilter[MAX_CLIENTS];
	bool m_aDragVisited[MAX_CLIENTS][doudizhu::MAX_HAND_CARDS] = {};
	bool m_aDragging[MAX_CLIENTS] = {};
	doudizhu::ESessionState m_LastDragState = doudizhu::ESessionState::LOBBY;
	int m_LastDragActingSeat = -1;

	// One queued chat line with its per receiver stand-in. The line is sent a few
	// ticks after the stand-in identity was snapped, so every receiver has
	// processed a snapshot that names the stand-in before the message uses it.
	struct CQueuedChat
	{
		bool m_Active = false;
		// FIFO position. Only the oldest unfinished line of a slot may project or
		// use that slot, so a newer line never replaces an identity a receiver is
		// about to be shown.
		int m_Sequence = 0;
		int m_SpeakerClientId = -1;
		int m_Team = 0;
		int m_VersionFlags = 0;
		int m_QueuedTick = 0;
		int m_Slot = 0;
		char m_aText[256] = "";
		doudizhu::CVisualIdentity m_Identity;
		// A line the server wrote as the "system" author. It shares the queue, the
		// slots and the pending books above with the chat of real clients; only the
		// private message channel, the receive filter and the log prefix differ.
		bool m_SystemMessage = false;
		// Per receiver: still to send, or already served.
		bool m_aPending[MAX_CLIENTS] = {};
		bool m_aSent[MAX_CLIENTS] = {};
	};
	static constexpr int MAX_QUEUED_CHATS = 32;
	CQueuedChat m_aQueuedChat[MAX_QUEUED_CHATS];
	int m_QueuedChatSequence = 0;
	int m_QueuedChatNext = 0;
	// pProxy marks the receiver whose snapshot hides the real speaker and that
	// therefore needs the stand-in identity. Returns false when no free queue
	// entry exists, in which case the caller must fall back to the stock path.
	bool QueueChat(int ChatterClientId, int Team, const char *pText, int VersionFlags, const bool *pProxy);
	// Stock receive condition of one client, so the routed path delivers to
	// exactly the receivers the broadcast would have reached.
	bool ReceivesChat(int ReceiverClientId, int Team, int VersionFlags) const;
	void FlushQueuedChat(int ServerTick);
	// Snaps the stand-in of every line that still has a pending receiver for this
	// viewer, and records the tick it did so at. Every view uses the same chat
	// slots, so the flow of the viewer does not change what is projected here.
	void SnapChatHeads(int ViewerClientId, int ServerTick, bool *pUsedSnapIds);
	// Client info and player info only: the chat avatar needs a name and a skin,
	// and a tee in the world would be drawn over the table.
	void SnapChatIdentity(int Id, const doudizhu::CVisualIdentity &Identity);
	// Captures the display identity of the speaker at queue time, so a line is
	// delivered under the name and skin it was written with even if the speaker
	// changes them or disconnects before the message is due.
	void CaptureMessageIdentity(CQueuedChat &Message);
	// Queues one line of the "system" author for a single receiver. The text and the
	// author identity are localized here, and the line takes the next slot of the
	// same rotation a player line uses; SnapChatHeads then projects that identity
	// for the receiver. The line is sent as a received private message so the
	// client shows it the way it shows `/msg` traffic.
	bool QueueSystemWhisper(int ClientId, const char *pEnglish, const char *pChinese);

	// Local acceptance scaffolding.
	int m_TestAutoCooldown = 0;
	int m_TestLookPhase = 0;
	static constexpr int MAX_TEST_INPUT_CARDS = doudizhu::MAX_HAND_CARDS;
	int m_TestInputCooldown = 0;
	int m_TestInputStep = 0;
	// Separate pacing for the lobby entry driver: it runs while no seat is held,
	// so it must not consume the cooldown of the in-table driver. The pacing is
	// per client: a shared pair let the first client in the loop starve every
	// later one, which kept a second probe client stuck in the resource room.
	int m_aTestLobbyCooldown[MAX_CLIENTS] = {};
	int m_aTestLobbyStep[MAX_CLIENTS] = {};
	// Consecutive ticks the client has been standing in the lobby. The entry
	// driver waits for it so a human has a window to walk around before the
	// synthetic press takes the seat, and any flow change restarts the count.
	int m_aTestLobbySeen[MAX_CLIENTS] = {};
	// Code room progress of the acceptance driver. The round the four clicks were
	// planned for is kept so the same challenge is never answered twice, and the
	// planned candidate indices are kept so the three frames of one press all aim
	// at the same card even while the earlier presses lift their own cards. A
	// challenge that the driver already failed once is remembered per client, so
	// only the lowest client id manufactures the rejected-then-accepted path.
	int m_aTestVerificationRound[MAX_CLIENTS] = {};
	int m_aTestVerificationPicks[MAX_CLIENTS][doudizhu::VERIFICATION_CODE_LENGTH] = {};
	int m_aTestVerificationPickCount[MAX_CLIENTS] = {};
	// Press phase of the code room driver. It cannot share the lobby driver's
	// phase: the VERIFY press that opened the room leaves that phase in the middle
	// of its three frames, and resuming it here would press a candidate before a
	// plan existed.
	int m_aTestVerificationStep[MAX_CLIENTS] = {};
	// Round whose CONFIRM was already sent. Waiting on it is what stops a
	// submitted challenge from being clicked and confirmed a second time.
	int m_aTestVerificationAnswered[MAX_CLIENTS] = {};
	bool m_aTestVerificationWrongDone[MAX_CLIENTS] = {};
	// Server tick the driver last wrote code room progress at, used only to bound a
	// press that never lands and report it once instead of running forever.
	int m_aTestVerificationLastTick[MAX_CLIENTS] = {};
	// One shot acceptance actions: the handoff press and the spectator pose and
	// emoticon probes. Each runs once per client so a real client packet is never
	// mixed with a repeated synthetic gesture.
	// Each one shot action keeps its own step and pacing, so the handoff press and
	// the spectator probe never consume each other's phases.
	bool m_aTestHandoffDone[MAX_CLIENTS] = {};
	int m_aTestHandoffStep[MAX_CLIENTS] = {};
	int m_aTestHandoffCooldown[MAX_CLIENTS] = {};
	bool m_aTestSpectatorActionDone[MAX_CLIENTS] = {};
	int m_aTestSpectatorActionStep[MAX_CLIENTS] = {};
	int m_aTestSpectatorActionCooldown[MAX_CLIENTS] = {};
	// Jump is a boolean input, so the projected tee needs an edge of its own: a
	// held key is not a jump, and the window keeps the pose for a few ticks.
	int m_aSpectatorJumpTick[MAX_CLIENTS] = {};
	int m_aTestInputCards[MAX_TEST_INPUT_CARDS] = {};
	int m_TestInputCardCount = 0;
	static constexpr int MAX_TEST_PROJECTION_HISTORY = 800;
	int m_TestProjectionHistoryCount = 0;
	void AutoPlayForTest();
	void SweepLookTargetForTest();
	void DriveInputForTest();
	void FillBots();
	void StartHandWhenLobbyReady();
	bool DriveBotSeat(char *pError, int ErrorSize);
	// Builds the read only view of the table a bot may reason from: its own hand
	// plus public facts. Never copies another seat's hand.
	doudizhu::CBotObservation BuildBotObservation(int Seat) const;
	// Pins the level of a seat when it becomes a bot. Reads the per seat override
	// first and falls back to the global level, so a hand can compare both.
	doudizhu::EBotLevel BotLevelForSeat(int Seat) const;
	// Reads Config(), which is not const in the base controller, so this helper
	// cannot be const either. It only reads.
	doudizhu::EBotLevel ResolveBotLevel(int Seat);
	bool m_aSeatIsBot[doudizhu::MAX_SEATS] = {false, false, false, false};
	int m_aBotChoice[doudizhu::MAX_SEATS] = {-1, -1, -1, -1};
	// Level that was in force when the seat became a bot. Kept per seat so a
	// config change mid hand cannot switch the search under a running hand.
	doudizhu::EBotLevel m_aBotLevel[doudizhu::MAX_SEATS] = {doudizhu::EBotLevel::BASIC, doudizhu::EBotLevel::BASIC, doudizhu::EBotLevel::BASIC, doudizhu::EBotLevel::BASIC};
	// A human seat delegated to the AI keeps its client id, hand and owner so
	// the player stays in the game and keeps their beans. The AI driver simply
	// plays the turn while this flag is set.
	bool m_aSeatDelegate[doudizhu::MAX_SEATS] = {};
	// Last seat state the projection was told about: a delegated human seat is
	// drawn as server-driven so it can show its Auto/Resume button, but its
	// identity is still the human name.
	bool m_aSeatDrivenDisplay[doudizhu::MAX_SEATS] = {};
	doudizhu::CBotThinkGate m_BotThink;
	int m_BotRetryTick = -1;
	// Public-only social reactions (item throws, active emoticons, eye emotes)
	// for pure AI and handoff seats; delegated human seats are never driven here.
	doudizhu::CBotSocialController m_BotSocial;
	int m_SocialHandIndex = -1;
	int m_SocialActionCount = 0;
	bool m_SocialSettleHandled = false;
	bool IsPureBotSeat(int Seat) const;
	void UpdateBotSocial();
	void EmitBotEmoticon(int BotSeat, int Emoticon);
	void DispatchBotSocialThrow(const doudizhu::CBotSocialEvent &Event, int NowTick);
	// Hover-triggered item wheel per client. Inactive by default; opened only
	// while the cursor hovers a valid opponent seat or spectator.
	doudizhu::CItemWheelState m_aItemWheel[MAX_CLIENTS] = {};
	// Private per-connection nonce mixed into the idempotent item purchase key;
	// the sequence advances on every submitted purchase so a retry of the same
	// click can reuse the key while a new click can never collide.
	uint32_t m_aItemNonce[MAX_CLIENTS] = {};
	uint32_t m_aItemSequence[MAX_CLIENTS] = {};
	bool m_aItemPending[MAX_CLIENTS] = {};
	// Display-only item projectiles live in a bounded controller pool with no
	// game-world entity and no SnapNewId allocation: each viewer resolves stable
	// snapshot ids in [0, MAX_CLIENTS) strictly disjoint from real players and
	// projected UI slots.
	doudizhu::CItemProjectilePool m_ItemProjectiles;
	void TickItemProjectiles(int NowTick);
	void SnapItemProjectiles(int SnappingClient, EClientFlow Flow, int ServerTick, bool *pUsedSnapIds);
	void DriveButtonForTest(int ClientId);
	bool SeatDelegated(int Seat) const;
	bool IsSeatDriven(int Seat) const;
	void ClearSeatDelegate(int Seat);
	bool ToggleSeatDelegate(int ClientId);
	// Emits one native, event-only table/lobby effect for one seat. Kind:
	// 0 spawn, 1 death, 2 birthday (delegate on), 3 finish (delegate off).
	void EmitSeatEffect(int Seat, int ClientId, int Kind);
	void ClearItemWheel(int ClientId);
	void UpdateItemWheelHover(int ClientId, int NowTick, bool RefreshSpectators);
	void ApplyItemWheelToProjectionInput(int ClientId);
	bool HandleItemWheelClick(int ClientId, const vec2 &ViewerTarget, int NowTick);
	bool TryPurchaseItem(int ClientId, doudizhu::EItemKind Item, const doudizhu::CItemTarget &Target);
	void ProcessItemResults();

	int m_aTestProjectionLastTick[MAX_CLIENTS + 1];
	void DumpProjectionForTest(int SnappingClient, const doudizhu::CProjection &Projection);
	void WriteProjectionFile(const char *pBaseName, int Tick, int ViewerClientId, const doudizhu::CProjection &Projection);

	// Region and flow helpers. Every one of them is the only place that decides
	// where a client is, so spawn, pin, projection and hit testing agree.
	doudizhu::ERegion RegionForClient(int ClientId) const;
	vec2 ClientOrigin(int ClientId) const;
	EClientFlow FlowForClient(int ClientId) const;
	void SetFlow(int ClientId, EClientFlow Flow);
	// Reconciles the stored flow with the session and the loading state. Returns
	// true when the flow changed, in which case the character was moved too.
	bool RefreshFlow(int ClientId);
	void PlaceCharacter(int ClientId);
	void UpdateCharacterInteraction(CCharacter *pChr, EClientFlow Flow) const;
	void UpdateSeatIdentities();
	void RefreshSeatIdentity(int Seat);
	void ReleaseSeatToLobby(int ClientId, int Seat);
	void SyncReleasedHandoffSeats();
	void HandOffSeat(int ClientId, int Seat);
	void MoveClientToLobby(int ClientId);
	// The one way out of a seat, shared by the kill key and the table's LEAVE
	// button: during a hand the seat is handed to the server, in the lobby it is
	// released, and the client always returns to the lobby.
	void LeaveSeat(int ClientId, int Seat);
	void EnterSpectator(int ClientId);
	void StartResourceLoading(int ClientId);
	// Repeats the skin address instruction to one client that has not entered the
	// lobby yet. The pacing lives in CResourceRoom, so this only decides whether
	// the client is a real 0.6 connection that the projected flow can serve and
	// formats the message from the configured base URL.
	void SendSkinReminder(int ClientId);
	// Confirms the resource room's JOIN button: READY becomes ENTERED and the
	// client moves to the lobby without taking a seat.
	void ConfirmLobbyEntry(int ClientId);
	// Seeds the private stream of one client and builds its first challenge. Only
	// the connection state is touched, so a reset can refresh the code of a
	// client that is already in the room without moving it.
	bool BeginVerificationChallenge(int ClientId);
	// Opens the card code room: generates the challenge of this client, switches
	// the flow to VERIFICATION and pins the character on the room anchor. It
	// never enters the lobby; SubmitVerification does that after a correct code.
	void StartVerification(int ClientId);
	// Submits the current selection. A wrong answer stays in the room with a new
	// challenge and an empty selection; only a correct one reaches the lobby.
	void SubmitVerification(int ClientId);

	void UpdateProjectionInput(int ViewerSeat);
	void UpdateLobbyProjectionInput(int ViewerSeat, int ClientId);
	// Fills the shared projection input with the challenge of one verifying
	// client. Every other view clears these fields first, so a code card can
	// never leak into a table, lobby or spectator snapshot.
	// Fills the shared projection input with the countryball options of the
	// entry language selection room for one client.
	void UpdateLanguageProjectionInput(int ClientId);
	void UpdateVerificationProjectionInput(int ClientId);
	void UpdateSpectatorProjectionInput(int ClientId);
	// Collects the watchers of the table for the table views: the lowest client
	// ids up to the number of listed positions, in one order for every viewer, so
	// two watchers never see a different five people. The visual ids those rows
	// are snapped as are captured per viewer in Snap from the built projection
	// (CaptureEmoticonRoutes), which is what the emoticon route reads.
	void UpdateSpectatorVisuals();
	void ClearSpectatorVisuals();
	bool TryJoinTable(int ClientId);
	bool CanJoinTable() const;
	// Raw input of a client that holds no seat.
	bool HandleLobbyInput(int ClientId, CNetObj_PlayerInput *pInput);
	// The resource room, the lobby and the spectator view share the lobby path.
	bool HandleSpectatorInput(int ClientId, CNetObj_PlayerInput *pInput);
	// Presses the first button the room or lobby currently offers, for the
	// acceptance driver. Goes through the same raw input path a client uses.
	void DriveLobbyEntryForTest(int ClientId);
	// Answers the card code of the verification room through the same raw input
	// path: four candidates in the order the code names them, then CONFIRM.
	void DriveVerificationForTest(int ClientId);
	// One shot acceptance press on the table LEAVE. It aims at the real button and
	// goes through HandleDirectInput, so the press a headless client cannot send is
	// the same one a mouse would produce. Gated by `sv_ddz_test_handoff`.
	void DriveHandoffForTest(int ClientId);
	// One shot acceptance pose and emoticon of a watcher, so the spectator avatars
	// have a non neutral action to verify. Gated by the same switch.
	void DriveSpectatorActionForTest(int ClientId);
	// The acceptance driver gives the single seat to the lowest connected client
	// id and lets every other driven client act as a spectator probe. Deciding by
	// id keeps the two clients from racing for the seat in the same tick.
	int LowestClientId() const;
	// Replaces the selection of a seat with one legal play, chosen at random from
	// the plays that can follow the previous one. Does nothing when the seat is
	// not to act or when the seat has to lead, because then every play is legal
	// and a suggestion would be arbitrary.
	void ApplyHint(int Seat);
	// Presses a button of the current non table view.
	bool TryPressRoomButton(int ClientId, const vec2 &ViewerRelativeTarget);
	void SnapProjection(int SnappingClient, const doudizhu::CProjection &Projection, bool *pUsedSnapIds);
	void UpdateVisualIds(int ViewerClientId);
	// Last fire counter the client's character accepted, or the last raw player
	// input while no live character exists yet.
	int CharacterInputFire(int ClientId) const;
	// Re-bases the room fire filter on CharacterInputFire() and closes a held
	// odd state forward by one release step.
	void RebaseRoomFireFilter(int ClientId);
	void UpdateFreezeWindows(int ServerTick);
	void EndDrag(int ClientId);
	void ToggleSeatBot(int ViewerSeat, int TargetSeat);
	void ApplyInputAction(int Seat, bool Confirm);
	void ClearSelection(int Seat);
	bool TrySelectCard(int Seat, const vec2 &ViewerRelativeTarget);
	bool TryToggleCard(int Seat, int Index);
	bool TryPressButton(int Seat, const vec2 &ViewerRelativeTarget);
	void UpdateLookTarget(int Seat, const vec2 &ViewerRelativeTarget);
	void ReportError(int Seat, const char *pError);
	// Audio. The sound set is embedded in the map, so a cue is one message to the
	// clients that can see the object it belongs to; there is no per view state
	// on the client that could be out of sync with the session.
	void PlayMapSound(int ClientId, doudizhu::ESound Sound);
	// Sends a cue to every client that is sitting at the table or watching it.
	void PlayTableSound(doudizhu::ESound Sound);
	// Turns the session's own progress into cues: a dealt hand, a crowned
	// landlord, new actions, whose turn it is and the result of the hand.
	void UpdateSessionAudio();
	// Table broadcasts. Event notices are queued so two actions in one tick do
	// not overwrite each other, and one notice is delivered per tick.
	void AnnounceReady(int Seat, bool Bot);
	void QueueReadyNotice(int Seat, bool Bot);
	void QueueTableNotice(const doudizhu::CActionRecord &Record);
	void UpdateSessionNotices();
	void FlushNotices();
	void UpdateReadyHearts();
	CReadyHeartEntity *m_apReadyHearts[doudizhu::TABLE_SEATS] = {nullptr, nullptr, nullptr};
	enum class ENoticeKind : unsigned char
	{
		READY = 0,
		ACTION,
	};
	struct CNoticeEvent
	{
		ENoticeKind m_Kind = ENoticeKind::READY;
		int m_Seat = -1;
		bool m_Bot = false;
		char m_aName[32] = "";
		doudizhu::CActionRecord m_Record;
		int m_Multiplier = 1;
	};
	// Ring queue of pending table notices. Sized generously above any burst a
	// single tick can produce; when full the oldest entry is dropped.
	static constexpr int MAX_PENDING_NOTICES = 64;
	std::vector<CNoticeEvent> m_vPendingNotices;
	int m_NoticeHandIndex = -1;
	int m_NoticeActionCount = 0;
	vec2 ViewerRelativeTarget(int ClientId) const;
	void SendStatus(int ClientId);
	bool IsSeatedClient(int ClientId) const;
	// Fills the per seat score the projection shows: the bean total of the current
	// owner, or the total of the name that earned the last hand of that seat. A
	// seat that never had a human owner shows 0.
	void UpdateSeatPoints();
	// Fills the per seat eye emote the projection shows: the seat holder's
	// character determines it, matching what the stock client draws for real
	// characters. Bots and empty seats read EMOTE_NORMAL.
	void UpdateSeatEmotes();
	// Captures the seat owners and the hand id when a hand is dealt. A hand that
	// is already captured keeps its names: a later handoff must not move the
	// earned delta to the client id that finished the hand.
	void CaptureHandOwners();
	// Queues the settlement of the current hand once, after the session settled
	// it. Idempotent across ticks: the hand id is remembered after the request was
	// accepted by the write queue.
	void FlushPointsSettlement();
	// Memory-only sparkle trail eligibility of the last settled hand, keyed to
	// the current connection and never persisted.
	bool HasVictoryTrail(int ClientId) const;
	void ClearVictoryTrail(int ClientId);
	void ClearVictoryTrails();
	// Replaces the eligibility with the winning side of the session's settlement.
	void AwardVictoryTrails();
	// Tells one player the delta of the hand they just played. Sent as a private
	// message of the "system" author.
	void SendPointsDelta(int ClientId, int Delta);
	// One line that explains the bean score and the negative balance rule. Sent to
	// every connection once, in the language it reads.
	void SayBeansIntro(int ClientId);
};

#endif // GAME_SERVER_GAMEMODES_DOUDIZHU_H
