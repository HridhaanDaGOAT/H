// Pulse Rating - automatic, local difficulty rating for Geometry Dash platformer levels.
//
// Active Movement Timer (AMT): only runs while the player is actually giving movement input
//   (0.25s grace window). Paused while idle, dead/respawning, or in menus.
// Click Intensity (CI): weighted inputs per active second, smoothed over time.
// The engine samples both every "Update Speed" seconds (settings slider, 0.10 - 5.00s).
// The rating is read-only: no setting exposes it, it is shown only after beating the level.

#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/EndLevelLayer.hpp>
#include <algorithm>
#include <cmath>
#include <vector>

using namespace geode::prelude;

namespace pulse {
	// ---- tuning constants -------------------------------------------------
	constexpr float kIdleGrace      = 0.25f; // seconds of "still counts as moving" after last input
	constexpr float kRapidTap       = 0.15f; // press within this of previous press = rapid tap
	constexpr float kReverseWindow  = 0.60f; // direction flip within this = reversal
	constexpr float kJumpCancel     = 0.12f; // jump released this fast = jump-cancel
	constexpr float kCiSmoothing    = 2.0f;  // seconds, time constant of the CI average
	constexpr float kCiMax          = 6.0f;  // weighted inputs / active second that maps to "max"
	constexpr float kCiShare        = 0.7f;  // rating share from CI
	constexpr float kDensityShare   = 0.3f;  // rating share from how continuously the player moves
	constexpr size_t kGraphPoints   = 60;

	// Panel placement on the end screen (offsets from screen center). Tweak to taste.
	constexpr float kPanelX = 0.f;
	constexpr float kPanelY = -92.f;

	struct State {
		bool platformer = false;
		bool waiting = true;      // true at start and after every respawn until first input
		bool finished = false;
		bool held[4] = {false, false, false, false}; // 1 = jump, 2 = left, 3 = right

		double clock = 0.0;
		float sinceInput = 10.f;
		double lastPressT = -10.0, lastDirT = -10.0, jumpDownT = -10.0;
		int lastDir = 0;

		float tickT = 0.f, winActive = 0.f, winWeight = 0.f;
		float ciSmooth = 0.f;
		bool hasCi = false;

		double sumS = 0.0, sumW = 0.0;
		float totalActive = 0.f;
		std::vector<float> samples;

		double rating = -1.0;
		double previous = -1.0;

		void reset() {
			bool plat = platformer;
			*this = State();
			platformer = plat;
		}

		void onRespawnOrDeath() {
			waiting = true;
			for (auto& h : held) h = false;
			sinceInput = 10.f;
			// the partial window is dropped on purpose: death/respawn must not pollute data
			tickT = 0.f; winActive = 0.f; winWeight = 0.f;
		}

		void onButton(bool down, int button) {
			if (!platformer || finished || button < 1 || button > 3) return;
			if (waiting) {
				if (!down) return;
				waiting = false; // first input after respawn resumes everything
			}
			if (down) {
				float w = 1.f;
				if (clock - lastPressT < kRapidTap) w += 1.f;
				lastPressT = clock;
				if (button == 1) {
					jumpDownT = clock;
				} else {
					int opposite = button == 2 ? 3 : 2;
					bool flipped = lastDir != 0 && lastDir != button && clock - lastDirT < kReverseWindow;
					if (flipped || held[opposite]) w += 1.5f; // mid-air / quick direction reversal
					lastDir = button;
					lastDirT = clock;
				}
				held[button] = true;
				sinceInput = 0.f;
				winWeight += w;
			} else {
				if (button == 1 && clock - jumpDownT < kJumpCancel) winWeight += 1.f;
				held[button] = false;
			}
		}

		void takeSample(float windowLen) {
			if (winActive >= 0.02f && windowLen > 0.f) {
				float ciRate = winWeight / winActive;
				if (!hasCi) { ciSmooth = ciRate; hasCi = true; }
				else {
					// time-based EMA so the final scale doesn't depend on the chosen interval
					float alpha = 1.f - std::exp(-windowLen / kCiSmoothing);
					ciSmooth += alpha * (ciRate - ciSmooth);
				}
				float density = std::clamp(winActive / windowLen, 0.f, 1.f);
				float norm = std::clamp(kCiShare * (ciSmooth / kCiMax) + kDensityShare * density, 0.f, 1.f);
				float s = 1.f + 9.f * norm;
				samples.push_back(s);
				sumS += static_cast<double>(s) * winActive;
				sumW += winActive;
			}
			winActive = 0.f;
			winWeight = 0.f;
		}

		void tick(float dt) {
			if (!platformer || waiting || finished) return;
			clock += dt;
			bool moving = held[1] || held[2] || held[3];
			if (moving) sinceInput = 0.f; else sinceInput += dt;
			if (moving || sinceInput < kIdleGrace) {
				winActive += dt;
				totalActive += dt;
			}
			float interval = static_cast<float>(
				std::clamp(Mod::get()->getSettingValue<double>("update-speed"), 0.1, 5.0));
			tickT += dt;
			while (tickT >= interval) {
				tickT -= interval;
				takeSample(interval);
			}
		}

		void finish(const std::string& key) {
			if (!platformer || finished) return;
			if (tickT > 0.05f) takeSample(tickT);
			finished = true;
			if (sumW <= 0.0) { rating = -1.0; return; }
			rating = std::clamp(sumS / sumW, 1.0, 10.0);
			previous = Mod::get()->getSavedValue<double>(key, -1.0);
			Mod::get()->setSavedValue<double>(key, rating); // local, per-level, no edit UI
		}
	};

	inline State& state() {
		static State s;
		return s;
	}

	inline std::string levelKey(GJGameLevel* lvl) {
		return fmt::format("rating-{}-{}", static_cast<int>(lvl->m_levelID), std::string(lvl->m_levelName));
	}

	inline char const* tierName(double r) {
		if (r < 2.5) return "Relaxed";
		if (r < 4.5) return "Steady";
		if (r < 6.5) return "Tense";
		if (r < 8.5) return "Frantic";
		return "Brutal";
	}

	inline ccColor4F tierColor(double r) {
		if (r < 2.5) return {0.35f, 0.85f, 0.45f, 1.f};
		if (r < 4.5) return {0.55f, 0.85f, 0.30f, 1.f};
		if (r < 6.5) return {0.95f, 0.80f, 0.25f, 1.f};
		if (r < 8.5) return {0.95f, 0.50f, 0.20f, 1.f};
		return {0.90f, 0.20f, 0.20f, 1.f};
	}
}

class $modify(PulsePlayLayer, PlayLayer) {
	bool init(GJGameLevel* level, bool useReplay, bool dontCreateObjects) {
		if (!PlayLayer::init(level, useReplay, dontCreateObjects)) return false;
		auto& s = pulse::state();
		s.reset();
		s.platformer = level->isPlatformer();
		return true;
	}

	void fullReset() {
		PlayLayer::fullReset();
		bool plat = pulse::state().platformer;
		pulse::state().reset();
		pulse::state().platformer = plat;
	}

	void resetLevel() {
		PlayLayer::resetLevel();
		// Respawn at the last checkpoint: timer pauses until the next input.
		if (!pulse::state().finished) pulse::state().onRespawnOrDeath();
	}

	void destroyPlayer(PlayerObject* player, GameObject* obj) {
		PlayLayer::destroyPlayer(player, obj);
		if (player && player->m_isDead) pulse::state().onRespawnOrDeath();
	}

	void update(float dt) {
		PlayLayer::update(dt);
		pulse::state().tick(dt);
	}

	void levelComplete() {
		pulse::state().finish(pulse::levelKey(m_level));
		PlayLayer::levelComplete();
	}
};

class $modify(PulseBaseGameLayer, GJBaseGameLayer) {
	void handleButton(bool down, int button, bool isPlayer1) {
		GJBaseGameLayer::handleButton(down, button, isPlayer1);
		if (isPlayer1 && PlayLayer::get()) pulse::state().onButton(down, button);
	}
};

class $modify(PulseEndLayer, EndLevelLayer) {
	void customSetup() {
		EndLevelLayer::customSetup();

		auto& s = pulse::state();
		if (!s.platformer || !s.finished || s.rating < 0.0) return;

		auto win = CCDirector::sharedDirector()->getWinSize();
		auto center = CCPoint{win.width / 2.f + pulse::kPanelX, win.height / 2.f + pulse::kPanelY};

		auto panel = CCNode::create();
		panel->setID("pulse-rating-panel"_spr);
		panel->setPosition(center);

		auto bg = CCScale9Sprite::create("square02_001.png", {0, 0, 80, 80});
		bg->setContentSize({250.f, 56.f});
		bg->setOpacity(110);
		panel->addChild(bg);

		auto col = pulse::tierColor(s.rating);
		auto title = CCLabelBMFont::create(
			fmt::format("Pulse {:.1f} - {}", s.rating, pulse::tierName(s.rating)).c_str(), "goldFont.fnt");
		title->setScale(0.5f);
		title->setPosition({0.f, 17.f});
		title->setColor({
			static_cast<GLubyte>(col.r * 255), static_cast<GLubyte>(col.g * 255), static_cast<GLubyte>(col.b * 255)});
		panel->addChild(title);

		std::string sub = fmt::format("Active time {:.1f}s", s.totalActive);
		if (s.previous >= 0.0) sub += fmt::format("  |  Last {:.1f}", s.previous);
		auto subLabel = CCLabelBMFont::create(sub.c_str(), "chatFont.fnt");
		subLabel->setScale(0.55f);
		subLabel->setPosition({0.f, 3.f});
		panel->addChild(subLabel);

		if (Mod::get()->getSettingValue<bool>("show-graph") && s.samples.size() >= 2) {
			// downsample to kGraphPoints by averaging buckets
			std::vector<float> pts;
			size_t n = std::min(pulse::kGraphPoints, s.samples.size());
			for (size_t i = 0; i < n; i++) {
				size_t a = i * s.samples.size() / n;
				size_t b = std::max(a + 1, (i + 1) * s.samples.size() / n);
				float sum = 0.f;
				for (size_t j = a; j < b; j++) sum += s.samples[j];
				pts.push_back(sum / static_cast<float>(b - a));
			}
			auto draw = CCDrawNode::create();
			float w = 220.f, h = 14.f, x0 = -w / 2.f, y0 = -22.f;
			for (size_t i = 1; i < pts.size(); i++) {
				auto toPt = [&](size_t k) {
					return CCPoint{
						x0 + w * static_cast<float>(k) / static_cast<float>(pts.size() - 1),
						y0 + h * (pts[k] - 1.f) / 9.f};
				};
				draw->drawSegment(toPt(i - 1), toPt(i), 0.8f, pulse::tierColor(pts[i]));
			}
			panel->addChild(draw);
		}

		m_mainLayer->addChild(panel, 10);
	}
};
