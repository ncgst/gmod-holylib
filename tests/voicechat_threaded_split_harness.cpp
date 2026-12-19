// Extracts and exercises the real production ThreadedVoiceFX namespace from
// source/modules/voicechat.cpp with deterministic Opus/engine adapters under
// AddressSanitizer / UndefinedBehaviorSanitizer / ThreadSanitizer.
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

static constexpr int MAX_PLAYERS = 128;
static constexpr int SAMPLERATE_GMOD_OPUS = 24000;
static constexpr int g_pDataBufferSize = 16384;
static constexpr int g_nCompressedSize = g_pDataBufferSize / 4;
static uint64_t fakeSteamID = 0x0110000100000001ULL;

struct FakeGlobals { double curtime = 10.0; int maxClients = 128; };
static FakeGlobals g_Globals;
static FakeGlobals* gpGlobals = &g_Globals;

static inline bool IsRealPlayerSlot(int slot) { return slot >= 0 && slot < gpGlobals->maxClients; }

struct FakeConVar
{
	int val;
	int GetInt() const { return val; }
};
static FakeConVar voicechat_threads{ 4 };

// Optional gate used to test worker backpressure deterministically.
struct PauseGate
{
	std::mutex m;
	std::condition_variable cv;
	bool armed = false;
	bool entered = false;
	bool released = false;

	void WaitIfArmed()
	{
		std::unique_lock<std::mutex> lk(m);
		if (!armed) return;
		entered = true;
		cv.notify_all();
		assert(cv.wait_for(lk, std::chrono::seconds(5), [&] { return released; }));
		armed = false;
	}
} g_PauseGate;

static std::atomic<int> g_LiveCodecAllocCount{ 0 };
static std::atomic<int> g_DecodeCalls{ 0 };
static std::atomic<int> g_EncodeCalls{ 0 };

namespace SteamOpus
{
	class Opus_FrameDecoder
	{
	public:
		uint32_t encodeSeq = 0;
		uint32_t decodeSeq = 0;
		std::thread::id ownerThread{};

		Opus_FrameDecoder() { g_LiveCodecAllocCount.fetch_add(1); }
		~Opus_FrameDecoder() { g_LiveCodecAllocCount.fetch_sub(1); }

		void CheckSingleThreadOwner()
		{
			auto tid = std::this_thread::get_id();
			if (ownerThread == std::thread::id{})
				ownerThread = tid;
			else
				assert(ownerThread == tid && "Codec touched from two different threads!");
		}
	};
}

// Synthetic packet wire format for deterministic end-to-end verification:
//   [0..7]   uint64_t steamId
//   [8..11]  uint32_t frameSeq (from input)
//   [12..15] uint32_t encodeSeq (monotonic per encoder codec)
//   [16..19] uint32_t encoderPtrHash (proves distinct encoder per channel)
//   [20..21] int16_t  sample0 (post-DSP sample)
//   [22..23] int16_t  resetCount (DSP stage state marker)
struct EncodedProbe
{
	uint64_t steamId;
	uint32_t frameSeq;
	uint32_t encodeSeq;
	uint32_t encoderTag;
	int16_t sample0;
	int16_t stateAccum;
};

namespace SteamVoice
{
	static int DecompressIntoBuffer(
		SteamOpus::Opus_FrameDecoder* codec,
		const char* inData, int inLen,
		char* outPcm, int maxOut)
	{
		assert(codec != nullptr);
		codec->CheckSingleThreadOwner();
		g_PauseGate.WaitIfArmed();
		g_DecodeCalls.fetch_add(1);
		codec->decodeSeq++;

		if (inLen < 4 || maxOut < 16)
			return -1; // degenerate frame -> triggers passthrough fallback

		uint32_t frameSeq = 0;
		memcpy(&frameSeq, inData, sizeof(uint32_t));
		int16_t baseSample = 1000;
		if (inLen >= 6)
			memcpy(&baseSample, inData + 4, sizeof(int16_t));

		int16_t* pcm = reinterpret_cast<int16_t*>(outPcm);
		// Store frameSeq in samples[0..1] and audio sample in samples[2..7]
		pcm[0] = (int16_t)(frameSeq & 0xFFFF);
		pcm[1] = (int16_t)((frameSeq >> 16) & 0xFFFF);
		for (int i = 2; i < 8; ++i)
			pcm[i] = baseSample;
		return 16; // 8 int16 samples
	}

	static int CompressIntoBuffer(
		uint64_t steamId, SteamOpus::Opus_FrameDecoder* codec,
		const char* inPcm, int inLen,
		char* outData, int maxOut, int)
	{
		assert(codec != nullptr);
		codec->CheckSingleThreadOwner();
		g_EncodeCalls.fetch_add(1);

		if (inLen < 16 || maxOut < (int)sizeof(EncodedProbe))
			return -1;

		const int16_t* pcm = reinterpret_cast<const int16_t*>(inPcm);
		EncodedProbe p{};
		p.steamId = steamId;
		p.frameSeq = (uint32_t)(uint16_t)pcm[0] | ((uint32_t)(uint16_t)pcm[1] << 16);
		p.encodeSeq = ++codec->encodeSeq;
		p.encoderTag = (uint32_t)(uintptr_t(codec) & 0xFFFFFFFFu);
		p.sample0 = pcm[2];
		p.stateAccum = pcm[3];
		memcpy(outData, &p, sizeof(p));
		return (int)sizeof(p);
	}
}

namespace VoiceEffects
{
	static constexpr int kMaxVoiceChannels = 4;
	static constexpr int MAX_VOICE_EFFECT_CHAIN = 16;

	enum Effects { None = 0, Volume = 1 };

	struct VoiceEffectData
	{
		Effects type = None;
		union { float volume; } data;
	};

	struct EffectStageState
	{
		int callCount = 0; // increments each frame, reset by ResetPlayerEffectState
	};

	struct PlayerEffectState
	{
		EffectStageState stages[MAX_VOICE_EFFECT_CHAIN];
	};

	static inline int NormalizeVoiceChannel(int ch)
	{
		return (ch >= 0 && ch < kMaxVoiceChannels) ? ch : 0;
	}

	static inline uint64_t MakeChannelSteamID(int nPlayerSlot, int nChannel)
	{
		return 0x011000017FFF0000ULL
			| (uint64_t)((nPlayerSlot + 1) & 0xFF)
			| ((uint64_t)(nChannel & 0xFF) << 8);
	}

	static inline void ResetPlayerEffectState(PlayerEffectState& st)
	{
		for (int i = 0; i < MAX_VOICE_EFFECT_CHAIN; ++i)
			st.stages[i].callCount = 0;
	}

	static void ApplySingleEffect(int16_t* samples, int nSamples, const VoiceEffectData& e, EffectStageState& st)
	{
		if (e.type == Volume && nSamples >= 4)
		{
			st.callCount++;
			samples[2] = (int16_t)std::lround((double)samples[2] * (double)e.data.volume);
			samples[3] = (int16_t)st.callCount; // expose stage continuity / reset to assertions
		}
	}
}

struct SVC_VoiceData
{
	int m_nFromClient = 0;
	int m_nLength = 0;
	const char* m_DataOut = nullptr;
	bool m_bProximity = true;
	int64_t m_xuid = 0;
};

struct SentPacket
{
	int recipientSlot;
	int recipientUserId;
	int fromSlot;
	bool proximity;
	std::vector<char> bytes;
};

static std::vector<SentPacket> g_SentPackets;

class IClient {};
class CBaseClient : public IClient
{
public:
	int slot = 0;
	int userId = 0;
	bool connected = false;

	bool IsConnected() const { return connected; }
	int GetPlayerSlot() const { return slot; }
	int GetUserID() const { return userId; }

	bool SendNetMsg(SVC_VoiceData& msg)
	{
		SentPacket p;
		p.recipientSlot = slot;
		p.recipientUserId = userId;
		p.fromSlot = msg.m_nFromClient;
		p.proximity = msg.m_bProximity;
		int nBytes = msg.m_nLength / 8;
		if (msg.m_DataOut && nBytes > 0)
			p.bytes.assign(msg.m_DataOut, msg.m_DataOut + nBytes);
		g_SentPackets.push_back(std::move(p));
		return true;
	}
};

static CBaseClient g_Clients[MAX_PLAYERS];

namespace Util
{
	static CBaseClient* GetClientByIndex(int idx)
	{
		if (idx < 0 || idx >= MAX_PLAYERS) return nullptr;
		return &g_Clients[idx];
	}
}

struct BroadcastAllRecord
{
	int talkerSlot;
	int talkerUserId;
	std::vector<char> bytes;
};
static std::vector<BroadcastAllRecord> g_BroadcastAll;

namespace Symbols
{
	using SV_BroadcastVoiceData = void(*)(IClient*, int, char*, int64_t);
}

static void FakeSVBroadcastVoiceData(IClient* cl, int nBytes, char* data, int64_t)
{
	auto* bc = static_cast<CBaseClient*>(cl);
	BroadcastAllRecord rec;
	rec.talkerSlot = bc->slot;
	rec.talkerUserId = bc->userId;
	if (data && nBytes > 0)
		rec.bytes.assign(data, data + nBytes);
	g_BroadcastAll.push_back(std::move(rec));
}

struct FakeDetour
{
	template<typename Fn>
	Fn GetTrampoline() const { return &FakeSVBroadcastVoiceData; }
};
static FakeDetour detour_SV_BroadcastVoiceData;
#define DETOUR_ISVALID(x) (true)

// INSERT_PRODUCTION_THREADED_VOICEFX

static std::vector<char> MakeInputFrame(uint32_t seq, int16_t sample = 1000)
{
	std::vector<char> buf(8, 0);
	memcpy(buf.data(), &seq, sizeof(uint32_t));
	memcpy(buf.data() + 4, &sample, sizeof(int16_t));
	return buf;
}

static void DrainUntil(size_t expectedSent, size_t expectedAll = 0)
{
	auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (g_SentPackets.size() < expectedSent || g_BroadcastAll.size() < expectedAll)
	{
		ThreadedVoiceFX::DrainAndBroadcast();
		if (g_SentPackets.size() >= expectedSent && g_BroadcastAll.size() >= expectedAll)
			break;
		assert(std::chrono::steady_clock::now() < deadline && "Timed out waiting for worker drain");
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
}

static void ResetClients()
{
	for (int i = 0; i < MAX_PLAYERS; ++i)
	{
		g_Clients[i].slot = i;
		g_Clients[i].userId = 1000 + i;
		g_Clients[i].connected = true;
	}
	g_SentPackets.clear();
	g_BroadcastAll.clear();
}

int main()
{
	ResetClients();

	// ------------------------------------------------------------------
	// Test 1: Decode-once 4-channel split + native SteamID + LeakWires fromSlot
	// ------------------------------------------------------------------
	{
		g_DecodeCalls.store(0);
		g_EncodeCalls.store(0);
		gpGlobals->curtime = 10.0;

		std::vector<ThreadedVoiceFX::RenderSpec> renders(4);
		float gains[4] = { 1.0f, 0.9f, 0.8f, 0.5f };
		for (int ch = 0; ch < 4; ++ch)
		{
			renders[ch].channel = (uint8_t)ch;
			renders[ch].stampChannelID = true;
			renders[ch].nEffects = 1;
			renders[ch].effects[0].type = VoiceEffects::Volume;
			renders[ch].effects[0].data.volume = gains[ch];
		}
		// ch 0: recipient 2 (3D clear) + recipient 3 (2D NDoc meeting)
		renders[0].targets.push_back({ 2, g_Clients[2].userId, 5, true });
		renders[0].targets.push_back({ 3, g_Clients[3].userId, 5, false });
		// ch 1: recipient 4 (2D radio) + recipient 6 (3D NRadio LeakWires from holder slot 9)
		renders[1].targets.push_back({ 4, g_Clients[4].userId, 5, false });
		renders[1].targets.push_back({ 6, g_Clients[6].userId, 9, true });
		// ch 2: recipient 7 (3D MuffleLight)
		renders[2].targets.push_back({ 7, g_Clients[7].userId, 5, true });
		// ch 3: recipient 8 (3D MuffleHeavy)
		renders[3].targets.push_back({ 8, g_Clients[8].userId, 5, true });

		auto in = MakeInputFrame(42, 1000);
		assert(ThreadedVoiceFX::EnqueueSplit(5, in.data(), (int)in.size(), std::move(renders)));
		DrainUntil(6);

		assert(g_DecodeCalls.load() == 1 && "Must decode Opus ONCE across all 4 channels!");
		assert(g_EncodeCalls.load() == 4 && "Must encode once per channel (not per target)!");

		auto findPkt = [](int recip) -> const SentPacket& {
			for (const auto& p : g_SentPackets)
				if (p.recipientSlot == recip) return p;
			assert(false && "Missing expected recipient packet");
			return g_SentPackets[0];
		};

		EncodedProbe p0a{}, p0b{}, p1a{}, p1b{}, p2{}, p3{};
		memcpy(&p0a, findPkt(2).bytes.data(), sizeof(p0a));
		memcpy(&p0b, findPkt(3).bytes.data(), sizeof(p0b));
		memcpy(&p1a, findPkt(4).bytes.data(), sizeof(p1a));
		memcpy(&p1b, findPkt(6).bytes.data(), sizeof(p1b));
		memcpy(&p2,  findPkt(7).bytes.data(), sizeof(p2));
		memcpy(&p3,  findPkt(8).bytes.data(), sizeof(p3));

		// Shared encode within channel 0 and channel 1, distinct encoders across channels 0..3
		assert(p0a.encoderTag == p0b.encoderTag && p0a.encodeSeq == p0b.encodeSeq);
		assert(p1a.encoderTag == p1b.encoderTag && p1a.encodeSeq == p1b.encodeSeq);
		assert(p0a.encoderTag != p1a.encoderTag);
		assert(p1a.encoderTag != p2.encoderTag);
		assert(p2.encoderTag  != p3.encoderTag);

		// Unique SteamIDs match MakeChannelSteamID(slot=5, ch)
		assert(p0a.steamId == VoiceEffects::MakeChannelSteamID(5, 0));
		assert(p1a.steamId == VoiceEffects::MakeChannelSteamID(5, 1));
		assert(p2.steamId  == VoiceEffects::MakeChannelSteamID(5, 2));
		assert(p3.steamId  == VoiceEffects::MakeChannelSteamID(5, 3));

		// Independent DSP gains applied to clean decoded PCM (not stacked on each other!)
		assert(p0a.sample0 == 1000);
		assert(p1a.sample0 == 900);
		assert(p2.sample0  == 800);
		assert(p3.sample0  == 500);

		// Proximity & LeakWires fromSlot preserved
		assert(findPkt(2).proximity == true  && findPkt(2).fromSlot == 5);
		assert(findPkt(3).proximity == false && findPkt(3).fromSlot == 5);
		assert(findPkt(4).proximity == false && findPkt(4).fromSlot == 5);
		assert(findPkt(6).proximity == true  && findPkt(6).fromSlot == 9);
	}

	// ------------------------------------------------------------------
	// Test 2: Channel 0 continuity across ApplyEffectThreaded <-> BroadcastSplitThreaded
	//         AND independent per-(slot, ch) idle-gap reset (> 0.5s)
	// ------------------------------------------------------------------
	{
		g_SentPackets.clear();
		g_BroadcastAll.clear();

		// 0.1s later: legacy ApplyEffectThreaded on slot 5 uses ch 0 -> stateAccum must increment (1 -> 2)!
		gpGlobals->curtime = 10.1;
		VoiceEffects::VoiceEffectData fx{};
		fx.type = VoiceEffects::Volume;
		fx.data.volume = 1.0f;
		auto in2 = MakeInputFrame(43, 1000);
		assert(ThreadedVoiceFX::Enqueue(5, g_Clients[5].userId, in2.data(), (int)in2.size(), &fx, 1));
		DrainUntil(0, 1);

		EncodedProbe pAll{};
		memcpy(&pAll, g_BroadcastAll[0].bytes.data(), sizeof(pAll));
		assert(pAll.steamId == fakeSteamID && "Legacy ApplyEffectThreaded preserves fakeSteamID");
		assert(pAll.stateAccum == 2 && "ch 0 state continued seamlessly from split to legacy!");
		assert(pAll.encodeSeq == 2 && "ch 0 encoder seq contiguous across split and legacy!");

		// Advance curtime to 10.45 (ch 0 idle 0.35s <= 0.5s -> keep; ch 2 idle 0.45s <= 0.5s -> keep)
		// Advance to 10.55 (ch 0 idle 0.45s <= 0.5s -> keep; ch 2 idle 0.55s > 0.5s -> reset!)
		gpGlobals->curtime = 10.55;
		std::vector<ThreadedVoiceFX::RenderSpec> renders(2);
		renders[0].channel = 0; renders[0].stampChannelID = true; renders[0].nEffects = 1;
		renders[0].effects[0] = fx;
		renders[0].targets.push_back({ 2, g_Clients[2].userId, 5, true });
		renders[1].channel = 2; renders[1].stampChannelID = true; renders[1].nEffects = 1;
		renders[1].effects[0] = fx;
		renders[1].targets.push_back({ 7, g_Clients[7].userId, 5, true });

		auto in3 = MakeInputFrame(44, 1000);
		assert(ThreadedVoiceFX::EnqueueSplit(5, in3.data(), (int)in3.size(), std::move(renders)));
		DrainUntil(2, 1);

		EncodedProbe pCh0{}, pCh2{};
		memcpy(&pCh0, g_SentPackets[0].bytes.data(), sizeof(pCh0));
		memcpy(&pCh2, g_SentPackets[1].bytes.data(), sizeof(pCh2));
		assert(pCh0.stateAccum == 3 && "Active ch 0 must NOT reset");
		assert(pCh2.stateAccum == 1 && "Idle ch 2 (>0.5s) MUST reset independently");
	}

	// ------------------------------------------------------------------
	// Test 3: Same-tick disconnect + slot reuse UserID guard (split & legacy)
	// ------------------------------------------------------------------
	{
		g_SentPackets.clear();
		g_BroadcastAll.clear();
		gpGlobals->curtime = 11.0;

		// Pause worker so we can swap UserID in slot 10 before DrainAndBroadcast runs.
		{
			std::lock_guard<std::mutex> lk(g_PauseGate.m);
			g_PauseGate.armed = true;
			g_PauseGate.entered = false;
			g_PauseGate.released = false;
		}

		std::vector<ThreadedVoiceFX::RenderSpec> renders(1);
		renders[0].channel = 2; renders[0].stampChannelID = true; renders[0].nEffects = 1;
		renders[0].effects[0].type = VoiceEffects::Volume;
		renders[0].effects[0].data.volume = 0.7f;
		renders[0].targets.push_back({ 10, g_Clients[10].userId, 1, true });
		renders[0].targets.push_back({ 11, g_Clients[11].userId, 1, true });

		auto in = MakeInputFrame(99, 1000);
		assert(ThreadedVoiceFX::EnqueueSplit(1, in.data(), (int)in.size(), std::move(renders)));

		{
			std::unique_lock<std::mutex> lk(g_PauseGate.m);
			assert(g_PauseGate.cv.wait_for(lk, std::chrono::seconds(3), [&] { return g_PauseGate.entered; }));
			// Slot 10 disconnected and a brand-new player reused slot 10 with a different UserID!
			g_Clients[10].userId = 99999;
			g_PauseGate.released = true;
			g_PauseGate.cv.notify_all();
		}

		DrainUntil(1);
		assert(g_SentPackets.size() == 1);
		assert(g_SentPackets[0].recipientSlot == 11 && "Stale slot-reused recipient must be skipped");
	}

	// ------------------------------------------------------------------
	// Test 4: High-concurrency multi-worker stress (32 talkers x 30 frames)
	//         verifies strict per-talker FIFO ordering & zero races under TSan/ASan
	// ------------------------------------------------------------------
	{
		g_SentPackets.clear();
		g_BroadcastAll.clear();
		gpGlobals->curtime = 20.0;

		constexpr int kTalkers = 32;
		constexpr int kFrames = 30;
		VoiceEffects::VoiceEffectData fx{};
		fx.type = VoiceEffects::Volume;
		fx.data.volume = 0.8f;

		for (int f = 0; f < kFrames; ++f)
		{
			gpGlobals->curtime += 0.02;
			for (int s = 0; s < kTalkers; ++s)
			{
				std::vector<ThreadedVoiceFX::RenderSpec> renders(2);
				renders[0].channel = 2; renders[0].stampChannelID = true; renders[0].nEffects = 1;
				renders[0].effects[0] = fx;
				renders[0].targets.push_back({ (uint8_t)(40 + s), g_Clients[40 + s].userId, (uint8_t)s, true });

				renders[1].channel = 3; renders[1].stampChannelID = true; renders[1].nEffects = 1;
				renders[1].effects[0] = fx;
				renders[1].targets.push_back({ (uint8_t)(80 + s), g_Clients[80 + s].userId, (uint8_t)s, true });

				auto in = MakeInputFrame((uint32_t)(1000 + f), 1000);
				assert(ThreadedVoiceFX::EnqueueSplit(s, in.data(), (int)in.size(), std::move(renders)));
			}
			// Drain periodically just like LuaThink ticks
			ThreadedVoiceFX::DrainAndBroadcast();
		}

		DrainUntil((size_t)(kTalkers * kFrames * 2));

		std::unordered_map<int, uint32_t> lastSeq;
		for (const auto& pkt : g_SentPackets)
		{
			EncodedProbe p{};
			memcpy(&p, pkt.bytes.data(), sizeof(p));
			auto it = lastSeq.find(pkt.recipientSlot);
			if (it != lastSeq.end())
				assert(p.frameSeq == it->second + 1 && "Per-talker FIFO frame order violated!");
			lastSeq[pkt.recipientSlot] = p.frameSeq;
		}
		assert((int)lastSeq.size() == kTalkers * 2);
	}

	// ------------------------------------------------------------------
	// Test 5: Backpressure cap (kMaxQueuePerWorker) + FreeSlot never dropped
	// ------------------------------------------------------------------
	{
		g_SentPackets.clear();
		gpGlobals->curtime = 30.0;
		{
			std::lock_guard<std::mutex> lk(g_PauseGate.m);
			g_PauseGate.armed = true;
			g_PauseGate.entered = false;
			g_PauseGate.released = false;
		}

		VoiceEffects::VoiceEffectData fx{};
		fx.type = VoiceEffects::Volume;
		fx.data.volume = 0.75f;

		// First frame enters worker 0 and pauses inside DecompressIntoBuffer.
		auto first = MakeInputFrame(1, 1000);
		assert(ThreadedVoiceFX::Enqueue(0, g_Clients[0].userId, first.data(), (int)first.size(), &fx, 1));
		{
			std::unique_lock<std::mutex> lk(g_PauseGate.m);
			assert(g_PauseGate.cv.wait_for(lk, std::chrono::seconds(3), [&] { return g_PauseGate.entered; }));
		}

		// Enqueue kMaxQueuePerWorker more frames onto worker 0 (slot 0 % 4 == 0).
		int accepted = 0;
		for (size_t i = 0; i < ThreadedVoiceFX::kMaxQueuePerWorker + 10; ++i)
		{
			auto in = MakeInputFrame((uint32_t)(i + 2), 1000);
			if (ThreadedVoiceFX::Enqueue(0, g_Clients[0].userId, in.data(), (int)in.size(), &fx, 1))
				accepted++;
		}
		assert(accepted == (int)ThreadedVoiceFX::kMaxQueuePerWorker && "Backpressure cap must reject excess frames!");

		// FreeSlot MUST still be queued even when worker queue is full!
		ThreadedVoiceFX::FreeSlot(0);

		{
			std::lock_guard<std::mutex> lk(g_PauseGate.m);
			g_PauseGate.released = true;
			g_PauseGate.cv.notify_all();
		}

		// StopWorkers joins every thread and frees all remaining codecs/state.
		ThreadedVoiceFX::StopWorkers();
		assert(g_LiveCodecAllocCount.load() == 0 && "Leaked Opus_FrameDecoder instances after StopWorkers!");
	}

	// ------------------------------------------------------------------
	// Test 6: Restart after StopWorkers (map change simulation, curtime rollback)
	// ------------------------------------------------------------------
	{
		ResetClients();
		gpGlobals->curtime = 1.0; // curtime rolled back after level change
		VoiceEffects::VoiceEffectData fx{};
		fx.type = VoiceEffects::Volume;
		fx.data.volume = 0.5f;

		std::vector<ThreadedVoiceFX::RenderSpec> renders(1);
		renders[0].channel = 3; renders[0].stampChannelID = true; renders[0].nEffects = 1;
		renders[0].effects[0] = fx;
		renders[0].targets.push_back({ 2, g_Clients[2].userId, 5, true });

		auto in = MakeInputFrame(1, 1000);
		assert(ThreadedVoiceFX::EnqueueSplit(5, in.data(), (int)in.size(), std::move(renders)));
		DrainUntil(1);

		EncodedProbe p{};
		memcpy(&p, g_SentPackets[0].bytes.data(), sizeof(p));
		assert(p.stateAccum == 1 && "State must start clean after level change!");
		assert(p.sample0 == 500);

		ThreadedVoiceFX::StopWorkers();
		assert(g_LiveCodecAllocCount.load() == 0);
	}

	std::printf("voicechat_threaded_split_harness: all 6 suites passed.\n");
	return 0;
}
