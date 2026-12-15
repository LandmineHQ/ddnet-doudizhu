#include <test/doudizhu_benchmark.h>
#include <game/server/doudizhu/bot_nn.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <string>

// The server's console loop references IsInterrupted(), which the test runner
// and the server entry point each provide. This standalone driver never starts
// the network server, so it is never interrupted.
bool IsInterrupted()
{
	return false;
}

namespace
{
void PrintUsage(const char *pProgram)
{
	std::printf("Usage: %s [--deals N] [--threads N] [--seed N] [--out FILE] [--summary FILE]\n"
				"          [--paired-only] [--full-hand] [--single-seat-ba] [--model FILE | --no-model]\n"
				"          [--worlds N] [--playouts N] [--depth N] [--candidates N] [--nodes N]\n",
		pProgram);
}

bool ParseInt(const char *pText, int MinValue, int MaxValue, int &Out)
{
	if(pText == nullptr || pText[0] == '\0')
		return false;
	char *pEnd = nullptr;
	errno = 0;
	const long Value = std::strtol(pText, &pEnd, 10);
	if(errno != 0 || pEnd == pText || *pEnd != '\0' || Value < MinValue || Value > MaxValue)
		return false;
	Out = static_cast<int>(Value);
	return true;
}

bool ParseSeed(const char *pText, uint64_t &Out)
{
	if(pText == nullptr || pText[0] == '\0')
		return false;
	char *pEnd = nullptr;
	errno = 0;
	const unsigned long long Value = std::strtoull(pText, &pEnd, 10);
	if(errno != 0 || pEnd == pText || *pEnd != '\0')
		return false;
	Out = static_cast<uint64_t>(Value);
	return true;
}

bool CreateParentDirectory(const std::string &Path, std::string &Error)
{
	const std::filesystem::path Parent = std::filesystem::path(Path).parent_path();
	if(Parent.empty())
		return true;
	std::error_code Code;
	std::filesystem::create_directories(Parent, Code);
	if(Code)
	{
		Error = std::string("cannot create directory '") + Parent.string() + "': " + Code.message();
		return false;
	}
	return true;
}

bool WriteTextFile(const std::string &Path, const std::string &Content, std::string &Error)
{
	if(!CreateParentDirectory(Path, Error))
		return false;
	std::ofstream File(Path, std::ios::binary | std::ios::trunc);
	if(!File)
	{
		Error = std::string("cannot open file '") + Path + "'";
		return false;
	}
	File.write(Content.data(), static_cast<std::streamsize>(Content.size()));
	File.flush();
	if(!File)
	{
		Error = std::string("cannot write file '") + Path + "'";
		return false;
	}
	File.close();
	if(!File)
	{
		Error = std::string("cannot close file '") + Path + "'";
		return false;
	}
	return true;
}

void PrintSummary(const doudizhu_benchmark::SCampaignSummary &Summary)
{
	std::printf("[bot-benchmark] seed=%llu deals=%d total_hands=%d completed=%d usable_deals=%d "
				"failed_actions=%d init_failed=%d guard_exhausted=%d invalid_settle=%d "
				"landlord_mismatch=%d\n",
		static_cast<unsigned long long>(Summary.m_Seed), Summary.m_Deals, Summary.m_TotalHands,
		Summary.m_CompletedHands, Summary.m_UsableDeals, Summary.m_FailedActions,
		Summary.m_InitializeFailed, Summary.m_GuardExhausted, Summary.m_InvalidSettle,
		Summary.m_LandlordMismatch);
	std::printf("[bot-benchmark] build=%s threads=%d cpu_cores=%d wall_seconds=%.3f "
				"settings worlds=%d playouts=%d depth=%d candidates=%d nodes=%d\n",
		Summary.m_DebugBuild ? "Debug" : "Release", Summary.m_Threads, Summary.m_CpuCores,
		Summary.m_WallSeconds, Summary.m_Settings.m_Worlds, Summary.m_Settings.m_PlayoutsPerWorld,
		Summary.m_Settings.m_MaxDepth, Summary.m_Settings.m_MaxCandidates, Summary.m_Settings.m_NodeBudget);
	for(int Deploy = 0; Deploy < 3; Deploy++)
	{
		const doudizhu_benchmark::SDeploymentSummary &D = Summary.m_aDeployments[Deploy];
		std::printf("[bot-benchmark] deploy=%s usable_hands=%d camp_wins=%d win_rate=%.4f "
					"ci95=[%.4f,%.4f] rot_ll=%d rot_bids=[%d,%d,%d,%d] rot_robs=%d rot_reveals=%d "
					"rotating_doubles=%d rotating_delta_sum=%lld mean_rotating_delta=%.3f\n",
			doudizhu_benchmark::DeploymentName(Deploy), D.m_UsableHands, D.m_CampWins, D.m_WinRate,
			D.m_WinRateLow, D.m_WinRateHigh, D.m_RotatingLandlordHands,
			D.m_aRotatingBids[0], D.m_aRotatingBids[1], D.m_aRotatingBids[2], D.m_aRotatingBids[3],
			D.m_RotatingRobs, D.m_RotatingReveals, D.m_RotatingDoubles, D.m_RotatingDeltaSum, D.m_MeanDelta);
	}
	for(int PairIndex = 0; PairIndex < 3; PairIndex++)
	{
		const doudizhu_benchmark::SPairSummary &P = Summary.m_Pairs[PairIndex];
		std::printf("[bot-benchmark] pair=%s primary=%d deals=%d first_wins=%d second_wins=%d "
					"only_first=%d only_second=%d both_won=%d both_lost=%d mcnemar_p=%.6f "
					"mean_delta=%.3f delta_ci95=[%.3f,%.3f] has_ci=%d\n",
			P.m_Name.c_str(), doudizhu_benchmark::IsPrimaryPair(PairIndex) ? 1 : 0, P.m_Deals,
			P.m_FirstWins, P.m_SecondWins, P.m_OnlyFirst, P.m_OnlySecond, P.m_BothWon, P.m_BothLost,
			P.m_McnemarP, P.m_MeanDelta, P.m_HasDeltaCi ? P.m_DeltaLow : 0.0,
			P.m_HasDeltaCi ? P.m_DeltaHigh : 0.0, P.m_HasDeltaCi ? 1 : 0);
		std::printf("[bot-benchmark] pair=%s stratum=landlord hands=%d first_wins=%d second_wins=%d "
					"only_first=%d only_second=%d mcnemar_p=%.6f mean_delta=%.3f\n",
			P.m_Name.c_str(), P.m_Landlord.m_Hands, P.m_Landlord.m_Wins, P.m_Landlord.m_OtherWins,
			P.m_Landlord.m_OnlyFirst, P.m_Landlord.m_OnlySecond, P.m_Landlord.m_McnemarP,
			P.m_Landlord.m_MeanDelta);
		std::printf("[bot-benchmark] pair=%s stratum=farmer hands=%d first_wins=%d second_wins=%d "
					"only_first=%d only_second=%d mcnemar_p=%.6f mean_delta=%.3f\n",
			P.m_Name.c_str(), P.m_Farmer.m_Hands, P.m_Farmer.m_Wins, P.m_Farmer.m_OtherWins,
			P.m_Farmer.m_OnlyFirst, P.m_Farmer.m_OnlySecond, P.m_Farmer.m_McnemarP,
			P.m_Farmer.m_MeanDelta);
		if(P.m_DiffLandlord.m_Hands > 0)
		{
			std::printf("[bot-benchmark] pair=%s stratum=same_landlord hands=%d first_wins=%d second_wins=%d "
						"only_first=%d only_second=%d mcnemar_p=%.6f mean_delta=%.3f\n",
				P.m_Name.c_str(), P.m_SameLandlord.m_Hands, P.m_SameLandlord.m_Wins,
				P.m_SameLandlord.m_OtherWins, P.m_SameLandlord.m_OnlyFirst,
				P.m_SameLandlord.m_OnlySecond, P.m_SameLandlord.m_McnemarP,
				P.m_SameLandlord.m_MeanDelta);
			std::printf("[bot-benchmark] pair=%s stratum=diff_landlord hands=%d first_wins=%d second_wins=%d "
						"only_first=%d only_second=%d mcnemar_p=%.6f mean_delta=%.3f\n",
				P.m_Name.c_str(), P.m_DiffLandlord.m_Hands, P.m_DiffLandlord.m_Wins,
				P.m_DiffLandlord.m_OtherWins, P.m_DiffLandlord.m_OnlyFirst,
				P.m_DiffLandlord.m_OnlySecond, P.m_DiffLandlord.m_McnemarP,
				P.m_DiffLandlord.m_MeanDelta);
		}
	}
	for(int Level = 0; Level < 3; Level++)
	{
		const doudizhu_benchmark::SLevelSummary &L = Summary.m_aLevels[Level];
		std::printf("[bot-benchmark] level=%s seat_hands=%d doubles=%d total_decisions=%lld "
					"play_decisions=%lld used_search=%lld fell_back=%lld max_decision_nodes=%d "
					"search_truncations=%lld mean_coverage=%.4f fallback_rate=%.4f search_rate=%.4f "
					"ms_per_play_decision=%.3f play_p50=%.3f play_p95=%.3f play_p99=%.3f play_max=%.3f\n",
			doudizhu_benchmark::LevelName(static_cast<doudizhu::EBotLevel>(Level)), L.m_SeatHands,
			L.m_Doubles, static_cast<long long>(L.m_Metrics.m_Decisions),
			static_cast<long long>(L.m_Metrics.m_PlayDecisions),
			static_cast<long long>(L.m_Metrics.m_UsedSearch),
			static_cast<long long>(L.m_Metrics.m_FellBack), L.m_Metrics.m_MaxDecisionNodes,
			static_cast<long long>(L.m_Metrics.m_SearchTruncations),
			doudizhu_benchmark::MeanSearchCoverage(L.m_Metrics), L.m_FallbackRate, L.m_SearchRate,
			L.m_PlayMsPerDecision, L.m_PlayMsP50, L.m_PlayMsP95, L.m_PlayMsP99, L.m_PlayMsMax);
	}
}
} // namespace

int main(int argc, char **argv)
{
	int Deals = 400;
	int Threads = 4;
	uint64_t Seed = 20261215ULL;
	std::string OutPath;
	std::string SummaryPath;
	std::string ModelPath;
	bool NoModel = false;
	bool PairedOnly = false;
	bool FullHand = false;
	bool SingleSeatBa = false;
	doudizhu_benchmark::CBotSearchSettings Settings = doudizhu_benchmark::ProductBenchmarkSettings();

	for(int Arg = 1; Arg < argc; Arg++)
	{
		const char *pOption = argv[Arg];
		if(std::strcmp(pOption, "--help") == 0 || std::strcmp(pOption, "-h") == 0)
		{
			PrintUsage(argv[0]);
			return 0;
		}
		if(std::strcmp(pOption, "--paired-only") == 0)
		{
			PairedOnly = true;
			continue;
		}
		if(std::strcmp(pOption, "--full-hand") == 0)
		{
			FullHand = true;
			continue;
		}
		if(std::strcmp(pOption, "--single-seat-ba") == 0)
		{
			SingleSeatBa = true;
			continue;
		}
		if(std::strcmp(pOption, "--no-model") == 0)
		{
			NoModel = true;
			continue;
		}
		if(Arg + 1 >= argc)
		{
			std::fprintf(stderr, "missing value for option '%s'\n", pOption);
			PrintUsage(argv[0]);
			return 2;
		}
		const char *pValue = argv[++Arg];
		if(std::strcmp(pOption, "--deals") == 0)
		{
			if(!ParseInt(pValue, 1, 1000000, Deals))
			{
				std::fprintf(stderr, "invalid --deals '%s'\n", pValue);
				return 2;
			}
		}
		else if(std::strcmp(pOption, "--threads") == 0)
		{
			if(!ParseInt(pValue, 1, 256, Threads))
			{
				std::fprintf(stderr, "invalid --threads '%s'\n", pValue);
				return 2;
			}
		}
		else if(std::strcmp(pOption, "--seed") == 0)
		{
			if(!ParseSeed(pValue, Seed))
			{
				std::fprintf(stderr, "invalid --seed '%s'\n", pValue);
				return 2;
			}
		}
		else if(std::strcmp(pOption, "--out") == 0)
			OutPath = pValue;
		else if(std::strcmp(pOption, "--summary") == 0)
			SummaryPath = pValue;
		else if(std::strcmp(pOption, "--model") == 0)
			ModelPath = pValue;
		else if(std::strcmp(pOption, "--worlds") == 0)
		{
			if(!ParseInt(pValue, 1, 10000, Settings.m_Worlds))
			{
				std::fprintf(stderr, "invalid --worlds '%s'\n", pValue);
				return 2;
			}
		}
		else if(std::strcmp(pOption, "--playouts") == 0)
		{
			if(!ParseInt(pValue, 1, 1000, Settings.m_PlayoutsPerWorld))
			{
				std::fprintf(stderr, "invalid --playouts '%s'\n", pValue);
				return 2;
			}
		}
		else if(std::strcmp(pOption, "--depth") == 0)
		{
			if(!ParseInt(pValue, 1, 1000, Settings.m_MaxDepth))
			{
				std::fprintf(stderr, "invalid --depth '%s'\n", pValue);
				return 2;
			}
		}
		else if(std::strcmp(pOption, "--candidates") == 0)
		{
			if(!ParseInt(pValue, 1, 1000, Settings.m_MaxCandidates))
			{
				std::fprintf(stderr, "invalid --candidates '%s'\n", pValue);
				return 2;
			}
		}
		else if(std::strcmp(pOption, "--nodes") == 0)
		{
			if(!ParseInt(pValue, 1, 10000000, Settings.m_NodeBudget))
			{
				std::fprintf(stderr, "invalid --nodes '%s'\n", pValue);
				return 2;
			}
		}
		else
		{
			std::fprintf(stderr, "unknown option '%s'\n", pOption);
			PrintUsage(argv[0]);
			return 2;
		}
	}

	if(NoModel)
	{
		doudizhu::SetGlobalExpertModel(nullptr);
		std::printf("[bot-benchmark] expert neural model disabled (--no-model)\n");
	}
	else if(!ModelPath.empty())
	{
		std::string ModelError;
		std::shared_ptr<const doudizhu::CBotNeuralModel> pModel =
			doudizhu::LoadExpertModelFromFile(ModelPath.c_str(), &ModelError);
		if(!pModel)
		{
			std::fprintf(stderr, "error: failed to load --model '%s': %s\n",
				ModelPath.c_str(), ModelError.c_str());
			return 2;
		}
		doudizhu::SetGlobalExpertModel(std::move(pModel));
		std::printf("[bot-benchmark] loaded expert neural model: %s\n", ModelPath.c_str());
	}
	else
	{
		std::error_code Code;
		const std::filesystem::path ExeDir =
			std::filesystem::absolute(std::filesystem::path(argv[0]), Code).parent_path();
		std::vector<std::string> Candidates = {
			"data/doudizhu_ai.bin",
			"../data/doudizhu_ai.bin",
			(ExeDir / "data/doudizhu_ai.bin").string(),
			(ExeDir / "../data/doudizhu_ai.bin").string(),
		};
		bool Loaded = false;
		std::string LastError;
		for(const std::string &Candidate : Candidates)
		{
			if(!std::filesystem::exists(Candidate, Code))
				continue;
			std::shared_ptr<const doudizhu::CBotNeuralModel> pModel =
				doudizhu::LoadExpertModelFromFile(Candidate.c_str(), &LastError);
			if(pModel)
			{
				doudizhu::SetGlobalExpertModel(std::move(pModel));
				std::printf("[bot-benchmark] loaded expert neural model: %s\n", Candidate.c_str());
				Loaded = true;
				break;
			}
		}
		if(!Loaded)
			std::fprintf(stderr, "warning: no expert neural model loaded (%s); EXPERT bot using search fallback\n",
				LastError.empty() ? "file not found" : LastError.c_str());
	}

	const doudizhu_benchmark::SCampaignSummary Summary = SingleSeatBa ?
		doudizhu_benchmark::RunSingleSeatBaCampaign(Deals, Seed, Threads, Settings) :
		(FullHand ?
				doudizhu_benchmark::RunFullHandCampaign(Deals, Seed, Threads, Settings) :
				(PairedOnly ?
						doudizhu_benchmark::RunPairedCampaign(Deals, Seed, Threads, Settings) :
						doudizhu_benchmark::RunCampaign(Deals, Seed, Threads, Settings)));
	PrintSummary(Summary);

	std::string Error;
	if(!OutPath.empty())
	{
		std::string Raw;
		doudizhu_benchmark::WriteRawJsonl(Summary, Raw);
		if(!WriteTextFile(OutPath, Raw, Error))
		{
			std::fprintf(stderr, "error: %s\n", Error.c_str());
			return 1;
		}
	}
	if(!SummaryPath.empty())
	{
		std::string Json;
		doudizhu_benchmark::WriteSummaryJson(Summary, Json);
		if(!WriteTextFile(SummaryPath, Json, Error))
		{
			std::fprintf(stderr, "error: %s\n", Error.c_str());
			return 1;
		}
	}

	const bool Ok = Summary.m_CompletedHands == Summary.m_TotalHands &&
		Summary.m_UsableDeals == Summary.m_Deals && Summary.m_FailedActions == 0 &&
		Summary.m_InitializeFailed == 0 && Summary.m_GuardExhausted == 0 &&
		Summary.m_InvalidSettle == 0 && (FullHand || Summary.m_LandlordMismatch == 0);
	if(!Ok)
	{
		std::fprintf(stderr, "benchmark invalid: first_error='%s'\n", Summary.m_FirstError.c_str());
		return 1;
	}
	return 0;
}
