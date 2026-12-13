#include <game/server/doudizhu/ready.h>

#include <gtest/gtest.h>

using namespace doudizhu;

// The automatic ready countdown is a pure timetable. These cases pin the
// timetable down, because the numbers are player facing copy: a wrong table
// would announce a wait the player cannot observe.

TEST(DouDizhuReady, TimetableIsThirtySeconds)
{
	EXPECT_EQ(READY_COUNTDOWN_SECONDS, 30);
	EXPECT_EQ(READY_REMINDER_COUNT, 8);
}

TEST(DouDizhuReady, ElapsedSecondsOfEveryReminder)
{
	const int aExpected[READY_REMINDER_COUNT] = {0, 10, 20, 25, 26, 27, 28, 29};
	for(int Index = 0; Index < READY_REMINDER_COUNT; Index++)
		EXPECT_EQ(ReadyReminderElapsed(Index), aExpected[Index]) << "index " << Index;
}

TEST(DouDizhuReady, RemainingSecondsOfEveryReminder)
{
	// Exactly the sequence a player is told: 30 20 10 5 4 3 2 1.
	const int aExpected[READY_REMINDER_COUNT] = {30, 20, 10, 5, 4, 3, 2, 1};
	for(int Index = 0; Index < READY_REMINDER_COUNT; Index++)
		EXPECT_EQ(ReadyReminderRemaining(Index), aExpected[Index]) << "index " << Index;
}

TEST(DouDizhuReady, IndexOutsideTheTimetableIsRejected)
{
	EXPECT_EQ(ReadyReminderElapsed(-1), -1);
	EXPECT_EQ(ReadyReminderElapsed(READY_REMINDER_COUNT), -1);
	EXPECT_EQ(ReadyReminderRemaining(-1), -1);
	EXPECT_EQ(ReadyReminderRemaining(READY_REMINDER_COUNT), -1);
}

TEST(DouDizhuReady, RemindersDueBeforeTheFirstSecond)
{
	// The first line is sent the moment the seat is taken, not on the next tick.
	EXPECT_EQ(ReadyRemindersDue(-5), 0);
	EXPECT_EQ(ReadyRemindersDue(-1), 0);
	EXPECT_EQ(ReadyRemindersDue(0), 1);
	EXPECT_EQ(ReadyRemindersDue(9), 1);
}

TEST(DouDizhuReady, RemindersDueFollowTheTimetable)
{
	EXPECT_EQ(ReadyRemindersDue(10), 2);
	EXPECT_EQ(ReadyRemindersDue(19), 2);
	EXPECT_EQ(ReadyRemindersDue(20), 3);
	EXPECT_EQ(ReadyRemindersDue(24), 3);
	EXPECT_EQ(ReadyRemindersDue(25), 4);
	EXPECT_EQ(ReadyRemindersDue(26), 5);
	EXPECT_EQ(ReadyRemindersDue(27), 6);
	EXPECT_EQ(ReadyRemindersDue(28), 7);
	EXPECT_EQ(ReadyRemindersDue(29), 8);
	// The last second of the countdown is also the deadline of the ready call, so
	// every reminder is already due there and nothing new appears afterwards.
	EXPECT_EQ(ReadyRemindersDue(30), 8);
	EXPECT_EQ(ReadyRemindersDue(100), 8);
}

TEST(DouDizhuReady, EverySecondDeliversEachReminderOnce)
{
	int aAnnounced[READY_REMINDER_COUNT] = {};
	int Count = 0;
	int Sent = 0;
	for(int Elapsed = 0; Elapsed <= 35 && Count < READY_REMINDER_COUNT; Elapsed++)
	{
		const int Due = ReadyRemindersDue(Elapsed);
		while(Sent < Due && Count < READY_REMINDER_COUNT)
		{
			aAnnounced[Count++] = ReadyReminderRemaining(Sent);
			Sent++;
		}
	}
	ASSERT_EQ(Count, READY_REMINDER_COUNT);
	const int aExpected[READY_REMINDER_COUNT] = {30, 20, 10, 5, 4, 3, 2, 1};
	for(int Index = 0; Index < READY_REMINDER_COUNT; Index++)
		EXPECT_EQ(aAnnounced[Index], aExpected[Index]) << "position " << Index;
}

TEST(DouDizhuReady, AStalledServerDoesNotSkipOrRepeatAReminder)
{
	// A tick that arrives late makes several reminders due at once. The countdown
	// still announces each of them exactly once, in order.
	const int aTicks[] = {0, 12, 26, 35};
	int aAnnounced[READY_REMINDER_COUNT] = {};
	int Count = 0;
	int Sent = 0;
	for(const int Elapsed : aTicks)
	{
		const int Due = ReadyRemindersDue(Elapsed);
		while(Sent < Due && Count < READY_REMINDER_COUNT)
		{
			aAnnounced[Count++] = ReadyReminderRemaining(Sent);
			Sent++;
		}
	}
	ASSERT_EQ(Count, READY_REMINDER_COUNT);
	const int aExpected[READY_REMINDER_COUNT] = {30, 20, 10, 5, 4, 3, 2, 1};
	for(int Index = 0; Index < READY_REMINDER_COUNT; Index++)
		EXPECT_EQ(aAnnounced[Index], aExpected[Index]) << "position " << Index;
}
