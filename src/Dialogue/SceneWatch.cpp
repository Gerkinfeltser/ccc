#include "SD/Dialogue/SceneWatch.h"

#include "SD/Core/Logging.h"
#include "SD/Dialogue/SceneTrigger.h"
#include "SD/Dialogue/SubtitleTap.h"

#include <chrono>

namespace SD::Dialogue
{
	namespace
	{
		using Clock = std::chrono::steady_clock;

		struct Line
		{
			RE::ActorHandle   speaker{};
			RE::FormID        id{ 0 };
			Clock::time_point at{};

			// Said to the player (a greeting in passing, a follower's aside, a merchant's
			// pitch).
			bool toPlayer{ false };
		};

		// Enough for a scene with a third voice plus a stray remark from across the
		// street.
		constexpr std::size_t kKept = 12;

		// How far back the other half of an exchange may have spoken.
		constexpr float kExchangeSeconds = 30.0f;

		// How close two speakers must be to count as one conversation.
		constexpr float kPairReach = 700.0f;

		// Roughly where a standing person's face is above their root. Only used to
		// check whether a scene is in front of the camera.
		constexpr float kHeadHeight = 110.0f;

		std::mutex              lock;
		std::array<Line, kKept> lines{};
		std::size_t             next{ 0 };
		std::size_t             stored{ 0 };

		// Who had a subtitle up at the last poll and its text, so a new line is a
		// change of text rather than every frame of the same one. Main thread only.
		struct Showing
		{
			std::string       text{};
			Clock::time_point at{};
			bool              counted{ false };  // recorded and logged as a line
		};
		std::unordered_map<RE::FormID, Showing> showing;

		// Most subtitles copied out in one poll. The engine shows one at a time with a
		// few queued; far more than that means a layout mismatch, so it's refused.
		constexpr std::size_t kMaxSubtitles = 16;
		constexpr std::size_t kImplausibleSubtitles = 256;

		// Lines the engine turned away with subtitles off (SubtitleTap), by speaker. Main
		// thread only.
		struct Asked
		{
			std::string       text{};
			Clock::time_point at{};  // the last time the engine was asked for it
		};
		std::unordered_map<RE::FormID, Asked> asked;

		// The engine may ask again for a line it refused. The same text from the same
		// person this soon after is the same line.
		constexpr float kSameLineSeconds = 1.0f;

		// A refused line counts as still being said this long after the engine last
		// asked for it. The voice and the line's estimated length cover the rest.
		constexpr float kAskedTalkingSeconds = 0.5f;

		constexpr float kAskedForgetSeconds = 30.0f;

		Log::OnceFlag firstHeardReported;
		Log::OnceFlag firstAskedReported;
		Log::OnceFlag layoutReported;

		// Is this line said to the player? Only the signals that mean addressed: the
		// dialogue item's target (set by greetings, SayTo and a scene's "speak to")
		// and the dialogue head-tracking slot. Not the default look-at, which points
		// at the player whenever they're nearby.
		[[nodiscard]] bool ToPlayer(RE::Actor* a_speaker)
		{
			auto* player = RE::PlayerCharacter::GetSingleton();
			if (!a_speaker || !player) {
				return false;
			}
			auto& data = a_speaker->GetActorRuntimeData();
			if (auto ref = data.dialogueItemTarget.get(); ref && ref.get() == player) {
				return true;
			}
			auto* process = data.currentProcess;
			auto* high = process ? process->high : nullptr;
			if (high) {
				auto ref = high->headTrackTarget[RE::HighProcessData::HEAD_TRACK_TYPE::kDialogue].get();
				return ref && ref.get() == player;
			}
			return false;
		}

		Line Record(RE::Actor* a_speaker)
		{
			const Line line{ a_speaker->GetHandle(), a_speaker->GetFormID(), Clock::now(), ToPlayer(a_speaker) };
			const std::scoped_lock guard{ lock };
			lines[next] = line;
			next = (next + 1) % kKept;
			stored = std::min(stored + 1, kKept);
			return line;
		}

		[[nodiscard]] float SecondsSince(Clock::time_point a_when, Clock::time_point a_now)
		{
			return std::chrono::duration<float>(a_now - a_when).count();
		}

		[[nodiscard]] float Distance(const RE::NiPoint3& a, const RE::NiPoint3& b)
		{
			const float dx = a.x - b.x;
			const float dy = a.y - b.y;
			const float dz = a.z - b.z;
			return std::sqrt(dx * dx + dy * dy + dz * dz);
		}

		// Someone the camera can stay on for a whole scene.
		[[nodiscard]] bool Usable(RE::Actor* a_actor, RE::Actor* a_player)
		{
			return a_actor && a_actor != a_player && a_actor->Is3DLoaded() && !a_actor->IsDead() &&
			       !a_actor->IsDisabled() && !a_actor->IsInCombat();
		}

		// Who an NPC is talking to, if the engine says: the dialogue item's target
		// first, then the head-tracking slots. Null when neither names an actor.
		[[nodiscard]] RE::NiPointer<RE::Actor> ListenerOf(RE::Actor* a_speaker, std::string_view& a_how)
		{
			auto& data = a_speaker->GetActorRuntimeData();

			if (auto ref = data.dialogueItemTarget.get(); ref) {
				if (auto* actor = ref->As<RE::Actor>(); actor && actor != a_speaker) {
					a_how = "their dialogue target"sv;
					return RE::NiPointer<RE::Actor>{ actor };
				}
			}

			auto* process = data.currentProcess;
			auto* high = process ? process->high : nullptr;
			if (!high) {
				return {};
			}

			using Track = RE::HighProcessData::HEAD_TRACK_TYPE;
			constexpr std::array kOrder{ Track::kDialogue, Track::kScript, Track::kProcedure, Track::kAction, Track::kDefault };
			for (const auto type : kOrder) {
				if (auto ref = high->headTrackTarget[type].get(); ref) {
					if (auto* actor = ref->As<RE::Actor>(); actor && actor != a_speaker) {
						a_how = "where they are looking"sv;
						return RE::NiPointer<RE::Actor>{ actor };
					}
				}
			}
			return {};
		}

		// The cosine of the angle between the camera's axis and this point: 1 dead
		// ahead. 1 too when there's no camera to ask, so nothing is refused for it.
		[[nodiscard]] float Facing(const RE::NiPoint3& a_point)
		{
			auto* camera = RE::PlayerCamera::GetSingleton();
			auto* root = camera ? camera->cameraRoot.get() : nullptr;
			if (!root) {
				return 1.0f;
			}

			const auto& eye = root->world.translate;
			float dx = a_point.x - eye.x;
			float dy = a_point.y - eye.y;
			float dz = a_point.z - eye.z;
			const float length = std::sqrt(dx * dx + dy * dy + dz * dz);
			if (length < 1.0f) {
				return 1.0f;
			}
			dx /= length;
			dy /= length;
			dz /= length;

			// The camera node looks down its own Y axis.
			const auto& r = root->world.rotate;
			return r.entry[0][1] * dx + r.entry[1][1] * dy + r.entry[2][1] * dz;
		}

		// Is this point in front of the camera, within the cone a_cos describes?
		[[nodiscard]] bool InView(const RE::NiPoint3& a_point, float a_cos)
		{
			return Facing(a_point) >= a_cos;
		}

		[[nodiscard]] RE::NiPoint3 HeadOf(RE::Actor* a_actor)
		{
			auto position = a_actor->GetPosition();
			position.z += kHeadHeight * a_actor->GetScale();
			return position;
		}

		// A new line from someone other than the player: kept, logged and handed to the
		// Director.
		void Hear(RE::Actor* a_actor, const std::string& a_text, bool a_subtitlesOff, std::vector<HeardLine>& a_heard)
		{
			const auto  line = Record(a_actor);
			const auto* scene = a_actor->GetCurrentScene();
			const char* name = a_actor->GetName();

			// The scene and its phase, which tells whether a line is story or filler (see
			// SceneScript.h).
			const std::string where = scene ?
				fmt::format(" | in a scene ({:08X} phase {})", scene->GetFormID(),
					static_cast<std::int32_t>(scene->currentPhaseIndex)) :
				std::string{};
			Log::Info(Log::Category::kDialogue, "Overheard | {} [{:08X}]{}{}{} | \"{}\""sv,
				(name && *name) ? name : "<unnamed>", a_actor->GetFormID(),
				line.toPlayer ? " | to you"sv : ""sv,
				where,
				a_subtitlesOff ? " | subtitles off"sv : ""sv,
				a_text.size() > 90 ? a_text.substr(0, 90) + "..." : a_text);
			a_heard.push_back(HeardLine{ a_actor->GetHandle(), a_text });
		}

		// Lines from the engine's subtitle list, with either subtitle setting on.
		void ReadSubtitles(RE::PlayerCharacter* a_player, RE::TESObjectREFR* a_partner, std::vector<HeardLine>& a_heard)
		{
			auto* manager = RE::SubtitleManager::GetSingleton();
			if (!manager) {
				showing.clear();
				return;
			}

			struct Entry
			{
				RE::ObjectRefHandle speaker{};
				std::string         text{};
			};
			std::array<Entry, kMaxSubtitles> entries{};
			std::size_t                      count = 0;
			{
				RE::BSSpinLockGuard guard{ manager->lock };
				if (manager->subtitles.size() > kImplausibleSubtitles) {
					if (layoutReported.Take()) {
						Log::Warn(Log::Category::kDialogue,
							"SubtitleManager reports {} subtitles; its layout does not match this build. "
							"Other people's conversations can only be heard through the dialogue hook."sv,
							manager->subtitles.size());
					}
					return;
				}
				for (const auto& info : manager->subtitles) {
					if (count >= entries.size()) {
						break;
					}
					const char* text = info.subtitle.c_str();
					entries[count++] = Entry{ info.speaker, text ? std::string{ text } : std::string{} };
				}
			}

			const auto                              clock = Clock::now();
			std::unordered_map<RE::FormID, Showing> now;
			for (std::size_t i = 0; i < count; ++i) {
				auto& entry = entries[i];
				auto  ref = entry.speaker.get();
				auto* actor = ref ? ref->As<RE::Actor>() : nullptr;
				if (!actor || entry.text.empty()) {
					continue;
				}
				const bool you = actor == static_cast<RE::Actor*>(a_player);

				const auto id = actor->GetFormID();
				const auto previous = showing.find(id);
				const bool fresh = previous == showing.end() || previous->second.text != entry.text;

				// Combat barks aren't conversation; skip anyone fighting.
				const bool counted = !you && ref.get() != a_partner && !actor->IsInCombat();

				// The player's own line goes to a filmed scene only (one the player started
				// takes it as a turn), never into the history the film key and auto mode read.
				if (fresh && you) {
					a_heard.push_back(HeardLine{ actor->GetHandle(), entry.text });
				}

				Showing shown = fresh ? Showing{ std::move(entry.text), clock, counted } : std::move(previous->second);
				if (fresh && counted) {
					if (firstHeardReported.Take()) {
						Log::Info(Log::Category::kDialogue,
							"Hearing other people's lines through the engine's subtitles."sv);
					}
					Hear(actor, shown.text, false, a_heard);
				}
				now[id] = std::move(shown);
			}

			showing = std::move(now);
		}

		// Lines the engine turned away because both subtitle settings are off.
		void ReadRefused(RE::PlayerCharacter* a_player, RE::TESObjectREFR* a_partner, std::vector<HeardLine>& a_heard)
		{
			for (auto& line : SubtitleTap::Take()) {
				auto* actor = RE::TESForm::LookupByID<RE::Actor>(line.speaker);
				if (!actor || actor == static_cast<RE::Actor*>(a_player) || line.text.empty()) {
					continue;
				}

				auto&      seen = asked[line.speaker];
				const bool fresh = seen.text != line.text || SecondsSince(seen.at, line.at) > kSameLineSeconds;
				seen.at = line.at;
				if (!fresh) {
					continue;
				}
				seen.text = std::move(line.text);

				if (actor == a_partner || actor->IsInCombat()) {
					continue;
				}
				if (firstAskedReported.Take()) {
					Log::Info(Log::Category::kDialogue,
						"Subtitles are off in the game's settings; hearing other people's lines as the game "
						"starts them instead."sv);
				}
				Hear(actor, seen.text, true, a_heard);
			}

			const auto clock = Clock::now();
			std::erase_if(asked, [&](const auto& a_entry) {
				return SecondsSince(a_entry.second.at, clock) > kAskedForgetSeconds;
			});
		}
	}

	void SceneWatch::OnLine(RE::Actor* a_speaker, const RE::DialogueResponse* a_response)
	{
		if (!a_speaker || !a_response) {
			return;
		}
		auto* player = RE::PlayerCharacter::GetSingleton();
		if (a_speaker == static_cast<RE::Actor*>(player)) {
			return;
		}
		Record(a_speaker);
	}

	std::vector<HeardLine> SceneWatch::Poll()
	{
		std::vector<HeardLine> heard;

		auto* player = RE::PlayerCharacter::GetSingleton();
		if (!player) {
			showing.clear();
			asked.clear();
			return heard;
		}

		// The player's own partner is their conversation (heard through the dialogue
		// hook), not a scene.
		RE::TESObjectREFR* partner = nullptr;
		if (auto* topics = RE::MenuTopicManager::GetSingleton()) {
			partner = topics->speaker.get().get();
		}

		ReadSubtitles(player, partner, heard);
		ReadRefused(player, partner, heard);
		return heard;
	}

	bool SceneWatch::Talking(const RE::Actor* a_actor)
	{
		if (!a_actor) {
			return false;
		}
		const auto id = a_actor->GetFormID();
		if (showing.contains(id)) {
			return true;
		}
		const auto refused = asked.find(id);
		return refused != asked.end() && SecondsSince(refused->second.at, Clock::now()) < kAskedTalkingSeconds;
	}

	bool SceneWatch::Deaf() noexcept
	{
		return SubtitleTap::SubtitlesOff() && !SubtitleTap::Installed();
	}

	RE::NiPointer<RE::Actor> SceneWatch::Listener(RE::Actor* a_speaker)
	{
		if (!a_speaker) {
			return {};
		}
		std::string_view how{};
		return ListenerOf(a_speaker, how);
	}

	std::vector<RE::ActorHandle> SceneWatch::RecentSpeakers(float a_maxAge)
	{
		std::vector<RE::ActorHandle> speakers;
		std::vector<RE::FormID>      seen;
		const auto                   now = Clock::now();

		const std::scoped_lock guard{ lock };
		for (std::size_t i = 0; i < stored; ++i) {
			const auto& line = lines[(next + kKept - 1 - i) % kKept];
			if (SecondsSince(line.at, now) > a_maxAge) {
				break;
			}
			if (std::find(seen.begin(), seen.end(), line.id) == seen.end()) {
				seen.push_back(line.id);
				speakers.push_back(line.speaker);
			}
		}
		return speakers;
	}

	std::optional<SceneCast> SceneWatch::Looked(float a_range, float a_viewCos)
	{
		auto* player = RE::PlayerCharacter::GetSingleton();
		auto* lists = RE::ProcessLists::GetSingleton();
		if (!player || !lists) {
			return std::nullopt;
		}

		// The player's own partner is the player's conversation, not a scene.
		RE::TESObjectREFR* partner = nullptr;
		if (auto* manager = RE::MenuTopicManager::GetSingleton()) {
			partner = manager->speaker.get().get();
		}

		const auto               here = player->GetPosition();
		RE::NiPointer<RE::Actor> best{};
		float                    bestFacing = a_viewCos;
		for (auto& handle : lists->highActorHandles) {
			// As Usable, but someone fighting can be filmed when asked for.
			auto actor = handle.get();
			if (!actor || actor.get() == player || !actor->Is3DLoaded() || actor->IsDead() || actor->IsDisabled() ||
				actor.get() == partner || Distance(here, actor->GetPosition()) > a_range) {
				continue;
			}
			if (const float facing = Facing(HeadOf(actor.get())); facing > bestFacing) {
				bestFacing = facing;
				best = actor;
			}
		}
		if (!best) {
			return std::nullopt;
		}

		SceneCast cast{};
		cast.speaker = best->GetHandle();
		cast.other = player->GetHandle();
		cast.how = "you, filming the one you're looking at"sv;
		cast.key = PairKey(best->GetFormID(), player->GetFormID());
		return cast;
	}

	std::optional<SceneCast> SceneWatch::Find(float a_range, bool a_strict, float a_viewCos, float a_maxAge)
	{
		auto* player = RE::PlayerCharacter::GetSingleton();
		if (!player) {
			return std::nullopt;
		}

		// Newest first, copied out so nothing below holds the lock while querying
		// actors.
		std::array<Line, kKept> recent{};
		std::size_t             count = 0;
		{
			const std::scoped_lock guard{ lock };
			for (std::size_t i = 0; i < stored; ++i) {
				recent[count++] = lines[(next + kKept - 1 - i) % kKept];
			}
		}
		if (count == 0) {
			return std::nullopt;
		}

		const auto now = Clock::now();
		if (SecondsSince(recent[0].at, now) > a_maxAge) {
			return std::nullopt;  // nobody has said anything lately
		}

		// The player's own partner is the player's conversation, not a scene.
		RE::TESObjectREFR* partner = nullptr;
		if (auto* manager = RE::MenuTopicManager::GetSingleton()) {
			partner = manager->speaker.get().get();
		}

		const auto here = player->GetPosition();

		// The same lines, in the form the back-and-forth test reads.
		std::array<HeardTurn, kKept> turns{};
		for (std::size_t i = 0; i < count; ++i) {
			turns[i] = HeardTurn{ recent[i].id, SecondsSince(recent[i].at, now), recent[i].toPlayer };
		}
		const std::span<const HeardTurn> history{ turns.data(), count };

		for (std::size_t i = 0; i < count; ++i) {
			const auto& line = recent[i];
			if (SecondsSince(line.at, now) > a_maxAge) {
				break;  // newest first, so everything after this is older still
			}

			auto speaker = line.speaker.get();
			if (!Usable(speaker.get(), player) || speaker.get() == partner) {
				continue;
			}

			std::string_view how{};
			auto             listener = ListenerOf(speaker.get(), how);
			const auto*      scene = speaker->GetCurrentScene();

			// Outside a scene, a line said to the player never starts anything (a
			// greeting, an aside, a merchant). Inside one it can, with a second voice from
			// the same scene (see StrictPair).
			if (a_strict && line.toPlayer && !scene) {
				continue;
			}

			// The other half of the exchange: someone else who spoke recently and is
			// standing with them. The one actually being addressed wins if several
			// qualify. In strict mode the pair also has to be a real conversation: both in
			// the same game scene, or a quick back-and-forth with none of it said to the
			// player. See StrictPair and Exchanges.
			RE::NiPointer<RE::Actor> other{};
			std::string_view         strictHow{};
			for (std::size_t j = 0; j < count; ++j) {
				const auto& reply = recent[j];
				if (reply.id == line.id || SecondsSince(reply.at, now) > kExchangeSeconds) {
					continue;
				}
				auto candidate = reply.speaker.get();
				if (!Usable(candidate.get(), player) || candidate.get() == partner ||
					Distance(candidate->GetPosition(), speaker->GetPosition()) > kPairReach) {
					continue;
				}

				std::string_view why{};
				if (a_strict) {
					const bool sameScene = scene && candidate->GetCurrentScene() == scene;
					const int  exchanges = sameScene || line.toPlayer || reply.toPlayer ?
						0 :
						Exchanges(history, line.id, reply.id, kReplyGapSeconds);
					switch (StrictPair(sameScene, line.toPlayer, reply.toPlayer, exchanges)) {
					case StrictPairing::kOneScene:
						why = "the two of them in one scene"sv;
						break;
					case StrictPairing::kOneSceneForYou:
						why = "the two of them in one scene, addressing you"sv;
						break;
					case StrictPairing::kBackAndForth:
						why = "a back-and-forth between them"sv;
						break;
					case StrictPairing::kNone:
						continue;
					}
				}

				const bool addressed = candidate.get() == listener.get();
				if (!other || addressed) {
					other = candidate;
					strictHow = why;
				}
				if (addressed) {
					break;
				}
			}

			const bool exchange = static_cast<bool>(other);
			if (exchange) {
				how = a_strict ? strictHow : "both of them speaking"sv;
			} else if (a_strict) {
				continue;
			} else if (listener && listener.get() != player && Usable(listener.get(), player) &&
					   listener.get() != partner &&
					   Distance(listener->GetPosition(), speaker->GetPosition()) <= kPairReach) {
				other = listener;
			} else {
				// One NPC talking to nobody in particular, or to the player: the player is the
				// other half of the frame.
				other = RE::NiPointer<RE::Actor>{ player };
				how = "you, as their audience"sv;
			}

			const float speakerDistance = Distance(here, speaker->GetPosition());
			const float otherDistance = other.get() == player ? speakerDistance : Distance(here, other->GetPosition());
			if (std::min(speakerDistance, otherDistance) > a_range) {
				continue;
			}

			// In front of the camera: either of them, or the space between them.
			if (a_viewCos > -1.0f) {
				const auto first = HeadOf(speaker.get());
				bool       seen = InView(first, a_viewCos);
				if (!seen && other.get() != player) {
					const auto second = HeadOf(other.get());
					const RE::NiPoint3 middle{ (first.x + second.x) * 0.5f, (first.y + second.y) * 0.5f,
						(first.z + second.z) * 0.5f };
					seen = InView(second, a_viewCos) || InView(middle, a_viewCos);
				}
				if (!seen) {
					continue;
				}
			}

			SceneCast cast{};
			cast.speaker = speaker->GetHandle();
			cast.other = other->GetHandle();
			cast.exchange = exchange;
			cast.how = how;
			cast.key = PairKey(speaker->GetFormID(), other->GetFormID());
			cast.sinceLine = SecondsSince(line.at, now);
			return cast;
		}

		return std::nullopt;
	}

	void SceneWatch::Reset()
	{
		const std::scoped_lock guard{ lock };
		lines = {};
		next = 0;
		stored = 0;
		showing.clear();
		asked.clear();
		static_cast<void>(SubtitleTap::Take());
	}
}
