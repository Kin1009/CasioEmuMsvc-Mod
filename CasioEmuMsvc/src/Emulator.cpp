#include "Emulator.hpp"
#include "Ctl/CtlServer.hpp"
#include "Chipset/T4xCore.hpp"
#include "Chipset/Chipset.hpp"
#include "Chipset/MMU.hpp"
#include "Logger.hpp"
#include "ModelConfig.h"
#include "ModelInfo.h"
#include "RendererBackend.h"
#if !defined(CASIOEMU_CORE_WEB) && !defined(__EMSCRIPTEN__) && !defined(__ANDROID__) && !defined(TEST_BUILD)
#include "Gui/Shell/SessionHost.h"
#endif
#include <SDL.h>
#include <algorithm>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <sstream>
#include <string>
#include <utility>
#include <vector>
#if defined(__APPLE__) || defined(__linux__)
#include <dlfcn.h>
#endif

namespace casioemu {
	namespace {
		// Map host SDL key codes to the plugin's architecture keys.
		static ArchKey ArchKeyFromSdl(SDL_Keycode key) {
			switch (key) {
			case SDLK_UP: return ArchKey::Up;
			case SDLK_DOWN: return ArchKey::Down;
			case SDLK_LEFT: return ArchKey::Left;
			case SDLK_RIGHT: return ArchKey::Right;
			case SDLK_RETURN: case SDLK_KP_ENTER: return ArchKey::EXE;
			case SDLK_ESCAPE: return ArchKey::EXIT;
			case SDLK_F1: return ArchKey::F1;
			case SDLK_F2: return ArchKey::F2;
			case SDLK_F3: return ArchKey::F3;
			case SDLK_F4: return ArchKey::F4;
			case SDLK_F5: return ArchKey::F5;
			case SDLK_F6: return ArchKey::F6;
			case SDLK_LSHIFT: case SDLK_RSHIFT: return ArchKey::Shift;
			case SDLK_LALT: case SDLK_RALT: return ArchKey::Alpha;
			case SDLK_HOME: return ArchKey::Home;
			// ON / AC / x10^x are the three keys used by the CG100 power-on
			// diagnostic combo. ON and AC are DIFFERENT things: ON is a
			// hardware wake event (no getkey), AC is the matrix key (0,0)
			// -> getkey 0x753f. x10^x is (4,1). Keyboard bindings:
			//   ON    = F9 (also SDL AC_HOME) -> power-on path
			//   AC    = Backspace               -> matrix (0,0)
			//   x10^x = x
			// All three are delivered as per-key down/up events, so holding
			// several of them at once sets several matrix bits together.
			case SDLK_F9: case SDLK_AC_HOME: return ArchKey::ON;
			case SDLK_BACKSPACE: return ArchKey::AC;
			case SDLK_x: return ArchKey::X10X;
			case SDLK_PERIOD: case SDLK_KP_DECIMAL: return ArchKey::Dot;
			case SDLK_PLUS: case SDLK_KP_PLUS: return ArchKey::Plus;
			case SDLK_MINUS: case SDLK_KP_MINUS: return ArchKey::Minus;
			case SDLK_ASTERISK: case SDLK_KP_MULTIPLY: return ArchKey::Multiply;
			case SDLK_SLASH: case SDLK_KP_DIVIDE: return ArchKey::Divide;
			case SDLK_0: case SDLK_KP_0: return ArchKey::D0;
			case SDLK_1: case SDLK_KP_1: return ArchKey::D1;
			case SDLK_2: case SDLK_KP_2: return ArchKey::D2;
			case SDLK_3: case SDLK_KP_3: return ArchKey::D3;
			case SDLK_4: case SDLK_KP_4: return ArchKey::D4;
			case SDLK_5: case SDLK_KP_5: return ArchKey::D5;
			case SDLK_6: case SDLK_KP_6: return ArchKey::D6;
			case SDLK_7: case SDLK_KP_7: return ArchKey::D7;
			case SDLK_8: case SDLK_KP_8: return ArchKey::D8;
			case SDLK_9: case SDLK_KP_9: return ArchKey::D9;
			default: return ArchKey::None;
			}
		}

		// Route a point in model skin coordinates to the CG100 KEYSC matrix using
		// the v53 button hitboxes (kiko = (row << 4) | col). All on-screen keys
		// declared in config.bin become clickable - no hardcoded key list.
		static bool ArchHitButton(const casioemu::ModelInfo& model, int mx, int my, int& row, int& col) {
			for (const auto& btn : model.buttons) {
				if (btn.rect.w <= 0 || btn.rect.h <= 0)
					continue;
				if (mx >= btn.rect.x && mx < btn.rect.x + btn.rect.w &&
					my >= btn.rect.y && my < btn.rect.y + btn.rect.h) {
					row = btn.kiko >> 4;
					col = btn.kiko & 0xF;
					return true;
				}
			}
			return false;
		}

		// The physical ON button's skin hitbox carries kiko 0x00 — the SAME as
		// the AC button (both derive from the CG50 combined AC/ON key). kiko
		// alone therefore cannot tell ON from AC; the skin's data-key is the
		// distinguishing identity: the ON button is "Power", AC is "Delete".
		// Route ON clicks to the hardware wake bridge, never to the matrix.
		static bool ArchIsPowerButton(const casioemu::ModelInfo& model, int mx, int my) {
			for (const auto& btn : model.buttons) {
				if (btn.rect.w <= 0 || btn.rect.h <= 0)
					continue;
				if (mx >= btn.rect.x && mx < btn.rect.x + btn.rect.w &&
					my >= btn.rect.y && my < btn.rect.y + btn.rect.h) {
					return btn.keyname == "Power";
				}
			}
			return false;
		}

		// Hit-test a point in model/face coordinates and return the button's
		// face rect. Used for the dark pressed-key overlay (no kiko needed).
		static bool ArchHitButtonRect(const casioemu::ModelInfo& model, int mx, int my, Rect& out) {
			for (const auto& btn : model.buttons) {
				if (btn.rect.w <= 0 || btn.rect.h <= 0)
					continue;
				if (mx >= btn.rect.x && mx < btn.rect.x + btn.rect.w &&
					my >= btn.rect.y && my < btn.rect.y + btn.rect.h) {
					out = btn.rect;
					return true;
				}
			}
			return false;
		}

		// Resolve a kiko ((row << 4) | col) to the button's face rect.
		static bool ArchButtonRectByKiko(const casioemu::ModelInfo& model, int kiko, Rect& out) {
			for (const auto& btn : model.buttons) {
				if (btn.kiko == kiko && btn.rect.w > 0 && btn.rect.h > 0) {
					out = btn.rect;
					return true;
				}
			}
			return false;
		}

		// Resolve an SDL key code to a button via its configured keyname, the
		// same binding Keyboard::Initialise() uses (SDL_GetKeyFromName).
		static bool ArchButtonRectBySdlKey(const casioemu::ModelInfo& model, int sdlKey, Rect& out) {
			for (const auto& btn : model.buttons) {
				if (btn.keyname.empty() || btn.rect.w <= 0 || btn.rect.h <= 0)
					continue;
				if (SDL_GetKeyFromName(btn.keyname.c_str()) == static_cast<SDL_Keycode>(sdlKey)) {
					out = btn.rect;
					return true;
				}
			}
			return false;
		}

		// Process-wide, intentionally never reset: a quit request means the whole
		// application is leaving, not just one of the multi-session emulators.
		// Trivially destructible, so workers may read it during static teardown.
		std::atomic<bool> g_process_quit{false};

		bool QuitRequested() noexcept {
			return g_process_quit.load(std::memory_order_acquire);
		}

		void RequestProcessQuit() noexcept {
			g_process_quit.store(true, std::memory_order_release);
		}

		// Dedicated SDL event used to run session teardown on the main loop,
		// outside PrepareActiveFrame() (which holds an Entry& into the session
		// vector). One event type per process.
		Uint32 ShutdownEventType() {
			static const Uint32 type = []() -> Uint32 {
				const Uint32 registered = SDL_RegisterEvents(1);
				return registered != static_cast<Uint32>(-1) ? registered
					: static_cast<Uint32>(SDL_USEREVENT + 7);
			}();
			return type;
		}

		std::atomic<bool> g_shutdown_posted{false};

		void PostShutdownEvent() {
			if (g_shutdown_posted.exchange(true, std::memory_order_acq_rel))
				return;
			SDL_Event event{};
			event.type = ShutdownEventType();
			SDL_PushEvent(&event);
		}

#if !defined(CASIOEMU_CORE_WEB) && !defined(__EMSCRIPTEN__) && !defined(__ANDROID__) && !defined(TEST_BUILD)
		// The primary emulator is the stack-owned session registered by
		// RegisterPrimary(); CloseSession() never removes index 0. Model paths
		// are unique per session, so comparing against the front entry is a
		// safe way to tell the primary from a closable secondary.
		bool IsPrimarySession(const Emulator& emulator) {
			const auto views = casioemu::session::List();
			if (views.empty())
				return false;
			return views.front().modelPath == emulator.model_path &&
				views.front().romPath == emulator.ModelDefinition.rom_path;
		}

		// Test hook: synthesize the exact close events the OS sends, so the
		// red-button and Cmd+Q paths are testable headlessly.
		void MaybePostTestClose(Emulator& emulator) {
			static const char* mode = std::getenv("CASIOEMU_TEST_CLOSE");
			if (!mode || !*mode)
				return;
			static const int delay_ms = []() {
				const char* value = std::getenv("CASIOEMU_TEST_CLOSE_MS");
				return value ? std::atoi(value) : 500;
			}();
			static const auto start = std::chrono::steady_clock::now();
			static bool sent = false;
			if (sent)
				return;
			const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - start).count();
			if (elapsed < delay_ms)
				return;
			sent = true;
			SDL_Event event{};
			if (std::strcmp(mode, "quit") == 0) {
				event.type = SDL_QUIT;
			}
			else {
				event.type = SDL_WINDOWEVENT;
				event.window.event = SDL_WINDOWEVENT_CLOSE;
				event.window.windowID = emulator.window ? SDL_GetWindowID(emulator.window) : 0;
			}
			SDL_PushEvent(&event);
		}
#endif

		// Bound the emulator's catch-up burst. The cycle rate is unchanged (the
		// budget is derived from wall time), but work is sliced into 2 ms quanta
		// instead of one ~9 ms block per 20 ms, cutting the time the UI thread
		// and the LCD worker wait for CPU/access_mx.
		unsigned int SliceTimerInterval(unsigned int interval) {
			constexpr unsigned int kMaxSliceMs = 2;
			return interval > kMaxSliceMs ? kMaxSliceMs : interval;
		}

		// CG100 is driven by an architecture-plugin SH4 core (Go). Its budget is
		// 200 MIPS; the plugin passes the same number to cg100_set_ips() so the
		// core's RTC/KEYSC time base agrees with the host clock.
		constexpr unsigned int kCg100CyclesPerSecond = 200000000;

		unsigned int GetLimitedCyclesPerSecond(int hardware_id) {
			switch (hardware_id) {
			// case HW_FX_5800P:
			case HW_ES_PLUS:
				return 128 * 1024 * 2;
			case HW_SOLARII:
				return 64 * 1024 * 2;
			case HW_CLASSWIZ:
				return 1024 * 1024 * 2;
			default:
				return 2048 * 1024 * 2;
			}
		}

		unsigned int GetEpsCyclesPerSecond(const ModelInfo& model) {
			constexpr unsigned int default_cycles_per_second = 100000;
			const auto iter = model.extra.find("cycles_per_second");
			if (iter == model.extra.end())
				return default_cycles_per_second;

			try {
				std::size_t pos = 0;
				const auto value = std::stoull(iter->second, &pos, 0);
				if (pos != iter->second.size() || value == 0 ||
					value > std::numeric_limits<unsigned int>::max())
					PANIC("Invalid EPS6800 cycles_per_second value: %s\n", iter->second.c_str());
				return static_cast<unsigned int>(value);
			}
			catch (const std::exception&) {
				PANIC("Invalid EPS6800 cycles_per_second value: %s\n", iter->second.c_str());
			}
			return default_cycles_per_second;
		}

		unsigned int GetEpsTimer1SourceHz(const ModelInfo& model) {
			const auto iter = model.extra.find("timer1_source_hz");
			if (iter == model.extra.end())
				return 0;

			try {
				std::size_t pos = 0;
				const auto value = std::stoull(iter->second, &pos, 0);
				if (pos != iter->second.size() || value == 0 ||
					value > std::numeric_limits<unsigned int>::max())
					PANIC("Invalid EPS6800 timer1_source_hz value: %s\n", iter->second.c_str());
				return static_cast<unsigned int>(value);
			}
			catch (const std::exception&) {
				PANIC("Invalid EPS6800 timer1_source_hz value: %s\n", iter->second.c_str());
			}
			return 0;
		}

		bool ShouldLimitSpeed(const ModelInfo& model) {
			return model.hardware_id == HW_TI_MULTI_VIEW || IsEpsFamily(model.hardware_id) || model.real_hardware ||
				model.extra.find("limit_spd") != model.extra.end();
		}

		unsigned int GetTimerInterval(int hardware_id) {
			const auto* descriptor = FindHardwareDescriptor(static_cast<unsigned short>(hardware_id));
			return descriptor ? descriptor->timer_interval_ms : 20;
		}

		bool HasSvgExtension(const std::string& path) {
			const auto ext = std::filesystem::path(path).extension().string();
			if (ext.size() != 4)
				return false;
			return (ext[0] == '.') &&
				(ext[1] == 's' || ext[1] == 'S') &&
				(ext[2] == 'v' || ext[2] == 'V') &&
				(ext[3] == 'g' || ext[3] == 'G');
		}

		std::string ReadBinaryFile(const std::string& path) {
			std::ifstream stream(path, std::ios::binary);
			if (!stream)
				return {};
			return {std::istreambuf_iterator<char>{stream}, std::istreambuf_iterator<char>{}};
		}

		SDL_Texture* CreateSizedSvgTexture(SDL_Renderer* renderer, const std::string& svg, int width, int height) {
			if (!renderer || svg.empty() || width <= 0 || height <= 0)
				return nullptr;
			SDL_RWops* rw = SDL_RWFromConstMem(svg.data(), static_cast<int>(svg.size()));
			if (!rw)
				return nullptr;
			SDL_Surface* surface = IMG_LoadSizedSVG_RW(rw, width, height);
			SDL_RWclose(rw);
			if (!surface) {
				SDL_Log("[Emulator][Warn] IMG_LoadSizedSVG_RW failed for interface SVG: %s", IMG_GetError());
				return nullptr;
			}
			SDL_Texture* texture = SDL_CreateTextureFromSurface(renderer, surface);
			SDL_FreeSurface(surface);
			if (texture)
				SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
			return texture;
		}

		SDL_Renderer* TryCreateRendererWithTargetTexture(SDL_Window* window, const std::string& driver_label, std::string& errors) {
			struct RendererAttempt {
				Uint32 flags;
				const char* label;
			};
			const RendererAttempt attempts[] = {
				{SDL_RENDERER_ACCELERATED | SDL_RENDERER_TARGETTEXTURE, "accelerated target texture"},
				{SDL_RENDERER_TARGETTEXTURE, "target texture"},
				{0, "default"}
			};

			for (const auto& attempt : attempts) {
				SDL_ClearError();
				SDL_Renderer* result = SDL_CreateRenderer(window, -1, attempt.flags);
				if (!result) {
					errors += driver_label;
					errors += ", ";
					errors += attempt.label;
					errors += ": ";
					errors += SDL_GetError();
					errors += "\n";
					continue;
				}

				SDL_RendererInfo info{};
				if (SDL_GetRendererInfo(result, &info) == 0 && (info.flags & SDL_RENDERER_TARGETTEXTURE)) {
					SDL_Log("[Emulator][Info] Using SDL renderer '%s' (%s, %s, flags=0x%x)",
						info.name ? info.name : "unknown",
						driver_label.c_str(),
						attempt.label,
						info.flags);
					return result;
				}

				errors += driver_label;
				errors += ", ";
				errors += attempt.label;
				errors += ": renderer does not support target textures\n";
				SDL_DestroyRenderer(result);
			}

			return nullptr;
		}

		SDL_Renderer* CreateRendererWithTargetTexture(SDL_Window* window) {
			const char* initial_hint_value = SDL_GetHint(SDL_HINT_RENDER_DRIVER);
			const std::string initial_hint = initial_hint_value ? initial_hint_value : "";
			const std::string initial_label = initial_hint.empty() ? "current renderer hint" : "renderer hint '" + initial_hint + "'";
			std::string errors;

			SDL_Renderer* result = TryCreateRendererWithTargetTexture(window, initial_label, errors);
			if (result)
				return result;

			if (!initial_hint.empty()) {
				SDL_SetHint(SDL_HINT_RENDER_DRIVER, nullptr);
				result = TryCreateRendererWithTargetTexture(window, "SDL default renderer selection", errors);
				if (result)
					return result;
			}

			if (initial_hint != "software") {
				SDL_SetHint(SDL_HINT_RENDER_DRIVER, "software");
				result = TryCreateRendererWithTargetTexture(window, "software renderer hint", errors);
				if (result)
					return result;
			}

			if (initial_hint.empty())
				SDL_SetHint(SDL_HINT_RENDER_DRIVER, nullptr);
			else
				SDL_SetHint(SDL_HINT_RENDER_DRIVER, initial_hint.c_str());
			SDL_SetError("No SDL renderer with target texture support is available.\n%s", errors.c_str());
			return nullptr;
		}
	}

	Emulator::Emulator(std::map<std::string, std::string>& _argv_map, bool _paused, std::shared_ptr<ModelResourceStore> resources)
		: Paused(_paused), model_resources(std::move(resources)), argv_map(_argv_map), chipset(*new Chipset(*this)), m_step_requested(false) {
		// std::lock_guard<decltype(access_mx)> access_lock(access_mx);

		if (_argv_map.find("headless") != _argv_map.end()) {
			// Desktop headless mode: no display is available. Switch SDL video to
			// the dummy driver before any window is created. Rendering still runs
			// into the normal offscreen composite target, so the debugger windows
			// (IDebugger), the LCD, screenshots and the ctl server all work.
			offscreen_rendering = true;
			const char* driver = SDL_GetCurrentVideoDriver();
			if (!driver || std::strcmp(driver, "dummy") != 0) {
				SDL_QuitSubSystem(SDL_INIT_VIDEO);
				SDL_SetHint(SDL_HINT_VIDEODRIVER, "dummy");
				if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0)
					PANIC("SDL video re-init (dummy) failed: %s\n", SDL_GetError());
			}
		}

		running = true;
		model_path = argv_map["model"];

		LoadModelDefition();

		int hardware_id = ModelDefinition.hardware_id;
		if (hardware_id < HW_MIN || hardware_id > HW_MAX)
			PANIC("Unknown hardware id %d\n", hardware_id);
		this->hardware_id = (HardwareId)hardware_id;
		const bool full_spd = !ShouldLimitSpeed(ModelDefinition);
		if (!full_spd) {
			cycles_per_second = GetLimitedCyclesPerSecond(hardware_id);
		}
		else {
			cycles_per_second = 1024 * 1024 * 8;
		}
		if (IsEpsFamily(hardware_id)) {
			cycles_per_second = GetEpsCyclesPerSecond(ModelDefinition);
			eps_timer1_source_hz = GetEpsTimer1SourceHz(ModelDefinition);
		}
		if (hardware_id == HW_TI_MULTI_VIEW) cycles_per_second = 1000000; // Microsecond scheduling, as in the reference JS.
		// Data-driven board models use an architecture core, not the built-in
		// chipset. The budget comes from the model descriptor, so adding a
		// future board (e.g. CG50/GIII) needs no change here.
		arch_descriptor = arch::FromModel(ModelDefinition);
		if (arch::IsBoardModel(ModelDefinition))
			cycles_per_second = arch::CycleBudget(arch_descriptor);
		timer_interval = GetTimerInterval(hardware_id);
		if (!IsEpsFamily(hardware_id) && hardware_id != HW_TI_MULTI_VIEW)
			timer_interval = SliceTimerInterval(timer_interval);

		cycles.Setup(cycles_per_second, timer_interval);
		// Board models (e.g. the SH4 CG100 pack) are driven by a plugin
		// architecture core; leave the built-in chipset completely idle.
		if (!arch::IsBoardModel(ModelDefinition))
			chipset.Setup();

		BatteryVoltage = 1.5;
		SolarPanelVoltage = 1.5;

		interface_background = ModelDefinition.sprites["rsd_interface"];
		if (interface_background.dest.x != 0 || interface_background.dest.y != 0)
			PANIC("rsd_interface must have dest x and y coordinate zero\n");

		auto width = interface_background.dest.w;
		auto height = interface_background.dest.h;
		try {
			std::size_t pos;

			auto width_iter = argv_map.find("width");
			if (width_iter != argv_map.end()) {
				width = std::stoi(width_iter->second, &pos, 0);
				if (pos != width_iter->second.size())
					PANIC("width parameter has extraneous trailing characters\n");
			}

			auto height_iter = argv_map.find("height");
			if (height_iter != argv_map.end()) {
				height = std::stoi(height_iter->second, &pos, 0);
				if (pos != height_iter->second.size())
					PANIC("height parameter has extraneous trailing characters\n");
			}
		}
		catch (std::invalid_argument const&) {
			PANIC("invalid width/height parameter\n");
		}
		catch (std::out_of_range const&) {
			PANIC("out of range width/height parameter\n");
		}
		SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "best");
		window = SDL_CreateWindow(
			std::string(ModelDefinition.model_name).c_str(),
			SDL_WINDOWPOS_UNDEFINED,
			SDL_WINDOWPOS_UNDEFINED,
			width, height,
			SDL_WINDOW_HIDDEN | SDL_WINDOW_RESIZABLE);
		if (!window)
			PANIC("SDL_CreateWindow failed: %s\n", SDL_GetError());
		SetPreferredRendererDriverHint();
		renderer = CreateRendererWithTargetTexture(window);
		if (!renderer)
			PANIC("SDL_CreateRenderer failed: %s\n", SDL_GetError());

		interface_is_svg = HasSvgExtension(ModelDefinition.interface_path);
		if (model_resources) {
			const auto interface_data = ReadModelResource(ModelDefinition.interface_path);
			if (interface_is_svg) interface_svg_data.assign(interface_data.begin(), interface_data.end());
			SDL_RWops* rw = SDL_RWFromConstMem(interface_data.data(), static_cast<int>(interface_data.size()));
			interface_surface = rw ? IMG_Load_RW(rw, 1) : nullptr;
		}
		else {
			const auto interface_path = GetModelFilePath(ModelDefinition.interface_path);
			if (interface_is_svg) interface_svg_data = ReadBinaryFile(interface_path);
			interface_surface = IMG_Load(interface_path.c_str());
		}
		if (!interface_surface)
			PANIC("IMG_Load failed: %s\n", IMG_GetError());
		interface_texture = SDL_CreateTextureFromSurface(renderer, interface_surface);

		SetupInternals();
		cycles.Reset();
		// EPS reset clears CPU/SFR state but preserves its RAM image. Do this before
		// the worker starts so firmware sees a clean reset with the restored RAM.
		if ((IsEpsFamily(hardware_id) || hardware_id == HW_TI_MULTI_VIEW) && !arch::IsBoardModel(ModelDefinition))
			chipset.Reset();
		if ((IsEpsFamily(hardware_id) || hardware_id == HW_TI_MULTI_VIEW) && argv_map.find("paused") != argv_map.end())
			SetPaused(true);
		#ifdef __EMSCRIPTEN__
		tick_thread = nullptr;
		#else
		const bool limit_spd = ShouldLimitSpeed(ModelDefinition);
		if (limit_spd) {
			tick_thread = new std::thread([this] {
				auto iteration_end = std::chrono::steady_clock::now();
				while (1) {
					{
						// std::lock_guard<decltype(access_mx)> access_lock(access_mx);
						if (!Running())
							break;
						TimerCallback();
					}

					iteration_end += std::chrono::milliseconds(timer_interval);
					auto now = std::chrono::steady_clock::now();
					if (iteration_end > now)
						std::this_thread::sleep_until(iteration_end);
					else // in case the computer is not fast enough or Paused
						iteration_end = now;
				}
				});
		}
		else {
			tick_thread = new std::thread([this] {
				while (1) {
					{
						const std::lock_guard execution_lock(access_mx);
						if (!Running())
							break;
						if (!Paused)
							Tick();
					}
				}
				});
			if (SDL_TimerID timer = SDL_AddTimer(
				25,
				[](Uint32 interval, void* param) -> Uint32 {
					auto emu = ((Emulator*)param);
					emu->chipset.EmulatorTick();
					return interval;
				},
				this))
				sdl_timers.push_back(timer);
		}
		if (!ModelDefinition.real_hardware && limit_spd) {
			if (SDL_TimerID timer = SDL_AddTimer(
				25,
				[](Uint32 interval, void* param) -> Uint32 {
					auto emu = ((Emulator*)param);
					emu->chipset.EmulatorTick();
					return interval;
				},
				this))
				sdl_timers.push_back(timer);
		}
		#endif

		RunStartupScript();

		if (!IsEpsFamily(hardware_id) && hardware_id != HW_TI_MULTI_VIEW && !arch::IsBoardModel(ModelDefinition))
			chipset.Reset();

		if (argv_map.find("paused") != argv_map.end())
			SetPaused(true);

		pause_on_mem_error = argv_map.find("pause_on_mem_error") != argv_map.end();
	}

	Emulator::Emulator(ModelInfo def, bool paused, bool headless, std::string modelPath) : Paused(paused), argv_map(*new std::map<std::string, std::string>()), chipset(*new Chipset(*this)), m_step_requested(false), headless(headless) {
		running = true;
		model_path = modelPath.empty() ? argv_map["model"] : std::move(modelPath);

		ModelDefinition = def;

		int hardware_id = ModelDefinition.hardware_id;
		if (hardware_id < HW_MIN || hardware_id > HW_MAX)
			PANIC("Unknown hardware id %d\n", hardware_id);
		this->hardware_id = (HardwareId)hardware_id;
		const bool full_spd = !ShouldLimitSpeed(ModelDefinition);
		if (!full_spd) {
			cycles_per_second = GetLimitedCyclesPerSecond(hardware_id);
		}
		else {
			cycles_per_second = 1024 * 1024 * 8;
		}
		if (IsEpsFamily(hardware_id)) {
			cycles_per_second = GetEpsCyclesPerSecond(ModelDefinition);
			eps_timer1_source_hz = GetEpsTimer1SourceHz(ModelDefinition);
		}
		if (hardware_id == HW_TI_MULTI_VIEW) cycles_per_second = 1000000; // Microsecond scheduling, as in the reference JS.
		// Data-driven board models use an architecture core, not the built-in
		// chipset. The budget comes from the model descriptor, so adding a
		// future board (e.g. CG50/GIII) needs no change here.
		arch_descriptor = arch::FromModel(ModelDefinition);
		if (arch::IsBoardModel(ModelDefinition))
			cycles_per_second = arch::CycleBudget(arch_descriptor);
		timer_interval = GetTimerInterval(hardware_id);
		if (!IsEpsFamily(hardware_id) && hardware_id != HW_TI_MULTI_VIEW)
			timer_interval = SliceTimerInterval(timer_interval);

		cycles.Setup(cycles_per_second, timer_interval);
		// Board models (e.g. the SH4 CG100 pack) are driven by a plugin
		// architecture core; leave the built-in chipset completely idle.
		if (!arch::IsBoardModel(ModelDefinition))
			chipset.Setup();

		BatteryVoltage = 1.5;
		SolarPanelVoltage = 1.5;
		if (!headless) {
			interface_background = ModelDefinition.sprites["rsd_interface"];
			if (interface_background.dest.x != 0 || interface_background.dest.y != 0)
				PANIC("rsd_interface must have dest x and y coordinate zero\n");

			auto width = interface_background.dest.w;
			auto height = interface_background.dest.h;
			try {
				std::size_t pos;

				auto width_iter = argv_map.find("width");
				if (width_iter != argv_map.end()) {
					width = std::stoi(width_iter->second, &pos, 0);
					if (pos != width_iter->second.size())
						PANIC("width parameter has extraneous trailing characters\n");
				}

				auto height_iter = argv_map.find("height");
				if (height_iter != argv_map.end()) {
					height = std::stoi(height_iter->second, &pos, 0);
					if (pos != height_iter->second.size())
						PANIC("height parameter has extraneous trailing characters\n");
				}
			}
			catch (std::invalid_argument const&) {
				PANIC("invalid width/height parameter\n");
			}
			catch (std::out_of_range const&) {
				PANIC("out of range width/height parameter\n");
			}
			SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "best");
			window = SDL_CreateWindow(
				std::string(ModelDefinition.model_name).c_str(),
				SDL_WINDOWPOS_UNDEFINED,
				SDL_WINDOWPOS_UNDEFINED,
				width, height,
				SDL_WINDOW_HIDDEN | SDL_WINDOW_RESIZABLE);
			if (!window)
				PANIC("SDL_CreateWindow failed: %s\n", SDL_GetError());
			SetPreferredRendererDriverHint();
			renderer = CreateRendererWithTargetTexture(window);
			if (!renderer)
				PANIC("SDL_CreateRenderer failed: %s\n", SDL_GetError());

			interface_is_svg = HasSvgExtension(ModelDefinition.interface_path);
			const auto interface_path = GetModelFilePath(ModelDefinition.interface_path);
			if (interface_is_svg) interface_svg_data = ReadBinaryFile(interface_path);
			interface_surface = IMG_Load(interface_path.c_str());
			if (!interface_surface)
				PANIC("IMG_Load failed: %s\n", IMG_GetError());
			interface_texture = SDL_CreateTextureFromSurface(renderer, interface_surface);
		}
		SetupInternals();
		cycles.Reset();
		// EPS reset clears CPU/SFR state but preserves its RAM image. Do this before
		// the worker starts so firmware sees a clean reset with the restored RAM.
		if ((IsEpsFamily(hardware_id) || hardware_id == HW_TI_MULTI_VIEW) && !arch::IsBoardModel(ModelDefinition))
			chipset.Reset();
		if (!headless) {
		#ifdef __EMSCRIPTEN__
			tick_thread = nullptr;
		#else
			const bool limit_spd = ShouldLimitSpeed(ModelDefinition);
			if (limit_spd) {
				tick_thread = new std::thread([this] {
					auto iteration_end = std::chrono::steady_clock::now();
					while (1) {
						{
							// std::lock_guard<decltype(access_mx)> access_lock(access_mx);
							if (!Running())
								break;
							TimerCallback();
						}

						iteration_end += std::chrono::milliseconds(timer_interval);
						auto now = std::chrono::steady_clock::now();
						if (iteration_end > now)
							std::this_thread::sleep_until(iteration_end);
						else // in case the computer is not fast enough or Paused
							iteration_end = now;
					}
					});
			}
			else {
				tick_thread = new std::thread([this] {
					while (1) {
						{
							const std::lock_guard execution_lock(access_mx);
							if (!Running())
								break;
							if (!Paused)
								Tick();
						}
					}
					});
				if (SDL_TimerID timer = SDL_AddTimer(
					25,
					[](Uint32 interval, void* param) -> Uint32 {
						auto emu = ((Emulator*)param);
						emu->chipset.EmulatorTick();
						return interval;
					},
					this))
					sdl_timers.push_back(timer);
			}
			if (!ModelDefinition.real_hardware && limit_spd) {
				if (SDL_TimerID timer = SDL_AddTimer(
					25,
					[](Uint32 interval, void* param) -> Uint32 {
						auto emu = ((Emulator*)param);
						emu->chipset.EmulatorTick();
						return interval;
					},
					this))
					sdl_timers.push_back(timer);
			}
		#endif

			RunStartupScript();
		}

		if (!IsEpsFamily(hardware_id) && hardware_id != HW_TI_MULTI_VIEW && !arch::IsBoardModel(ModelDefinition))
			chipset.Reset();
	}

	void Emulator::SetArchitectureCore(IEmulatorCore* core) {
		arch_core.store(core);
		last_arch_tick_ms = SDL_GetTicks();
#if defined(__APPLE__) || defined(__linux__)
		// The plugin is dlopen()ed with RTLD_GLOBAL, so its plain-C exports are
		// visible through RTLD_DEFAULT. Prefer the direct framebuffer/key-matrix
		// accessors over RenderFrame(): the latter resolves SDL via dlsym() inside
		// the plugin, which is not reliable when SDL is statically linked into
		// the host executable.
		arch_framebuffer_fn = reinterpret_cast<ArchFramebufferFn>(
			dlsym(RTLD_DEFAULT, "casioemu_arch_core_framebuffer"));
		arch_key_matrix_fn = reinterpret_cast<ArchKeyMatrixFn>(
			dlsym(RTLD_DEFAULT, "casioemu_arch_core_key_matrix"));
		// Physical ON button: hardware wake, no getkey (distinct from AC).
		arch_power_on_fn = reinterpret_cast<ArchPowerOnFn>(
			dlsym(RTLD_DEFAULT, "casioemu_arch_core_power_on"));
		// Physical RESET button: true CPU reset to the reset vector (cold boot).
		arch_reboot_fn = reinterpret_cast<ArchRebootFn>(
			dlsym(RTLD_DEFAULT, "casioemu_arch_core_reboot"));
		// Genuine OS diag entry: the plugin patches flash/boot state and resets
		// so the OS enters diag on its own next boot (no UI keypresses).
		arch_enter_diag_fn = reinterpret_cast<ArchEnterDiagFn>(
			dlsym(RTLD_DEFAULT, "casioemu_arch_core_enter_diag"));
		// Held-key bridge used by the Calculator panel's "To diagnostics mode"
		// macro button. These exports already exist in CG100SH4.plugin; no
		// emulator-side diagnostic logic is added.
		arch_key_down_fn = reinterpret_cast<ArchHeldKeyFn>(
			dlsym(RTLD_DEFAULT, "casioemu_arch_core_key_down"));
		arch_key_up_fn = reinterpret_cast<ArchHeldKeyFn>(
			dlsym(RTLD_DEFAULT, "casioemu_arch_core_key_up"));
		arch_release_all_fn = reinterpret_cast<ArchReleaseAllFn>(
			dlsym(RTLD_DEFAULT, "casioemu_arch_core_release_all"));
#endif
	}

	void Emulator::ArchSetHeldKey(int row, int col, bool down) {
		IEmulatorCore* core = arch_core.load(std::memory_order_acquire);
		if (!core || row < 0 || col < 0)
			return;
		// Idempotent host/plugin boundary: only the first down (and first up)
		// for a given level reaches the plugin. Re-asserting an already-held
		// key must not generate a new press edge.
		{
			std::lock_guard<std::mutex> lock(arch_held_mx);
			const auto key = std::make_pair(row, col);
			if (down) {
				if (!arch_held_keys.insert(key).second)
					return; // already held -> no new key_down
			} else {
				if (arch_held_keys.erase(key) == 0)
					return; // not held -> no new key_up
			}
		}
		if (ArchHeldKeyFn fn = down ? arch_key_down_fn : arch_key_up_fn)
			fn(core, row, col);
	}

	void Emulator::ArchTapKey(int row, int col) {
		// The plugin's raw matrix bridge performs down + deferred up plus enough
		// run slices for the OS scanner. It is self-releasing and does not touch
		// other held levels, so repeated taps cannot be swallowed by the host's
		// idempotence set.
		if (IEmulatorCore* core = arch_core.load(std::memory_order_acquire))
			if (arch_key_matrix_fn && row >= 0 && col >= 0)
				arch_key_matrix_fn(core, row, col);
	}

	void Emulator::ArchReleaseAllHeldKeys() {
		IEmulatorCore* core = arch_core.load(std::memory_order_acquire);
		{
			std::lock_guard<std::mutex> lock(arch_held_mx);
			arch_held_keys.clear(); // all levels are released at the core too
		}
		if (core && arch_release_all_fn)
			arch_release_all_fn(core);
	}

	bool Emulator::ArchReadFramebufferRGBA(unsigned char* out, int outLen) {
		IEmulatorCore* core = arch_core.load(std::memory_order_acquire);
		return core && arch_framebuffer_fn && arch_framebuffer_fn(core, out, outLen) != 0;
	}

	void Emulator::ArchPowerOn() {
		IEmulatorCore* core = arch_core.load(std::memory_order_acquire);
		if (core && arch_power_on_fn)
			arch_power_on_fn(core);
	}

	void Emulator::ArchReboot() {
		IEmulatorCore* core = arch_core.load(std::memory_order_acquire);
		if (core && arch_reboot_fn)
			arch_reboot_fn(core);
	}

	void Emulator::ArchEnterDiag(int mode) {
		IEmulatorCore* core = arch_core.load(std::memory_order_acquire);
		if (core && arch_enter_diag_fn)
			arch_enter_diag_fn(core, mode);
	}

	Emulator::~Emulator() {
		if (arch_lcd_texture) {
			SDL_DestroyTexture(arch_lcd_texture);
			arch_lcd_texture = nullptr;
		}
		// Deterministic teardown: stop the control channel, the CPU worker and
		// every peripheral worker (including the LCD update thread) before the
		// chipset or any process-wide state they touch is destroyed.
		ctl::OnShutdown(*this);
		StopAndJoin();

		// Peripherals own SDL resources (including screen capture and mirror
		// resources), so destroy them before the renderer they use.
		delete& chipset;

		if (!headless) {
			if (scaled_interface_texture)
				SDL_DestroyTexture(scaled_interface_texture);
			SDL_DestroyTexture(interface_texture);
			if (interface_surface)
				SDL_FreeSurface(interface_surface);
			SDL_DestroyRenderer(renderer);
			SDL_DestroyWindow(window);
		}
	}

	void Emulator::HandleMemoryError() {
		if (pause_on_mem_error) {
			logger::Info("execution Paused due to memory error\n");
			SetPaused(true);
		}
	}

	void Emulator::UIEvent(SDL_Event event) {
		if (event.type == ShutdownEventType()) {
#if !defined(CASIOEMU_CORE_WEB) && !defined(__EMSCRIPTEN__) && !defined(__ANDROID__) && !defined(TEST_BUILD)
			// Runs on the main loop after PrepareActiveFrame()/Frame(), so it
			// may clear the session vector safely. Every session's tick, LCD
			// and ctl worker is joined inside Shutdown()/StopAndJoin().
			casioemu::session::ShutdownAll();
#endif
			return;
		}
		if (headless)
			return;
		composite_dirty.store(true, std::memory_order_release);
		// std::lock_guard<decltype(access_mx)> access_lock(access_mx);
#ifndef CASIOEMU_CORE_WEB
		if (event.type == SDL_KEYDOWN) {
			if (event.key.keysym.sym == SDL_KeyCode::SDLK_F12) {
				if (event.key.keysym.mod & KMOD_CTRL) {
					if (recording_active.load()) {
						recording_stop_requested.store(true);
					}
					else {
						recording_requested.store(true);
					}
				}
				else {
					screenshot_requested.store(true);
				}
			}
		}
#endif
		// Plugin architecture core owns the keypad. Route keyboard and on-screen
		// clicks to it instead of the built-in nX-U16/U8 chipset. ImGui/IDE events
		// fall through to the normal handler; only calculator input is consumed.
		if (IEmulatorCore* core = arch_core.load()) {
			if (event.type == SDL_KEYDOWN || event.type == SDL_KEYUP) {
				const bool down = event.type == SDL_KEYDOWN;
				const ArchKey key = ArchKeyFromSdl(event.key.keysym.sym);
				if (key != ArchKey::None)
					core->Key(key, down);
				// Highlight the matching on-screen key. Ignore auto-repeat
				// keydowns so the release does not leave a stale overlay.
				if (!event.key.repeat)
					SetButtonHighlightBySdlKey(static_cast<int>(event.key.keysym.sym), down);
				return;
			}
			if (event.type == SDL_MOUSEBUTTONDOWN) {
				int mx = event.button.x - emu_rect.x;
				int my = event.button.y - emu_rect.y;
				if (emu_rect.w > 0 && emu_rect.h > 0) {
					mx = (int)(mx * (float)interface_background.dest.w / emu_rect.w);
					my = (int)(my * (float)interface_background.dest.h / emu_rect.h);
					int row = 0, col = 0;
					if (ArchHitButton(ModelDefinition, mx, my, row, col)) {
						SetButtonHighlight((row << 4) | col, true);
						if (ArchIsPowerButton(ModelDefinition, mx, my)) {
							// ON: hardware wake only, no getkey (AC stays matrix).
							if (arch_power_on_fn)
								arch_power_on_fn(core);
						}
						else if (arch_key_matrix_fn)
							arch_key_matrix_fn(core, row, col);
						else
							core->Key(ArchKey::EXE, true);
					}
				}
				return;
			}
			if (event.type == SDL_MOUSEBUTTONUP) {
				if (emu_rect.w > 0 && emu_rect.h > 0) {
					int mx = (int)((event.button.x - emu_rect.x) * (float)interface_background.dest.w / emu_rect.w);
					int my = (int)((event.button.y - emu_rect.y) * (float)interface_background.dest.h / emu_rect.h);
					int row = 0, col = 0;
					if (ArchHitButton(ModelDefinition, mx, my, row, col))
						SetButtonHighlight((row << 4) | col, false);
				}
				return;
			}
		}
		switch (event.type) {
		case SDL_MOUSEBUTTONDOWN:
		case SDL_MOUSEBUTTONUP:
			event.button.x -= emu_rect.x;
			event.button.x *= (float)interface_background.dest.w / emu_rect.w;
			event.button.y -= emu_rect.y;
			event.button.y *= (float)interface_background.dest.h / emu_rect.h;
			break;
		case SDL_FINGERDOWN:
		case SDL_FINGERUP: {
			// std::swap(event.tfinger.x,event.tfinger.y);
			int w, h;
			SDL_GetWindowSize(window, &w, &h);
			event.tfinger.x *= w;
			event.tfinger.y *= h;

			event.tfinger.x -= emu_rect.x;
			event.tfinger.x *= (float)interface_background.dest.w / emu_rect.w;
			event.tfinger.y -= emu_rect.y;
			event.tfinger.y *= (float)interface_background.dest.h / emu_rect.h;
			break;
		}
		}
		chipset.UIEvent(event);
	}

	void Emulator::ModelMouseEvent(int model_x, int model_y, bool down) {
		if (headless)
			return;
		composite_dirty.store(true, std::memory_order_release);
		if (IEmulatorCore* core = arch_core.load()) {
			// Track the pressed key for the dark overlay (board models have no
			// Keyboard::Frame()). Remember the exact rect on press so releasing
			// after dragging off the key still clears the right highlight.
			if (down) {
				Rect rect{};
				if (ArchHitButtonRect(ModelDefinition, model_x, model_y, rect)) {
					mouse_highlight_rect = rect;
					mouse_highlight_active = true;
					AddButtonHighlight(rect);
				}
			}
			else {
				if (mouse_highlight_active) {
					RemoveButtonHighlight(mouse_highlight_rect);
					mouse_highlight_active = false;
				}
			}
			if (!down)
				return;
			int row = 0, col = 0;
			if (ArchHitButton(ModelDefinition, model_x, model_y, row, col)) {
				if (ArchIsPowerButton(ModelDefinition, model_x, model_y)) {
					// ON: hardware wake only, no getkey.
					if (arch_power_on_fn)
						arch_power_on_fn(core);
				}
				else if (arch_key_matrix_fn)
					arch_key_matrix_fn(core, row, col);
				else
					core->Key(ArchKey::EXE, true);
			}
			return;
		}
		SDL_Event event{};
		event.type = down ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP;
		event.button.type = event.type;
		event.button.button = SDL_BUTTON_LEFT;
		event.button.state = down ? SDL_PRESSED : SDL_RELEASED;
		event.button.clicks = 1;
		event.button.x = model_x;
		event.button.y = model_y;
		chipset.UIEvent(event);
	}

	std::vector<Rect> Emulator::GetPressedButtonRects() const {
		const std::lock_guard<std::mutex> lock(pressed_rect_mx);
		return pressed_button_rects;
	}

	void Emulator::AddButtonHighlight(const Rect& rect) {
		const std::lock_guard<std::mutex> lock(pressed_rect_mx);
		pressed_button_rects.push_back(rect);
	}

	void Emulator::RemoveButtonHighlight(const Rect& rect) {
		const std::lock_guard<std::mutex> lock(pressed_rect_mx);
		for (auto it = pressed_button_rects.begin(); it != pressed_button_rects.end(); ++it) {
			if (it->x == rect.x && it->y == rect.y && it->w == rect.w && it->h == rect.h) {
				pressed_button_rects.erase(it);
				return;
			}
		}
	}

	void Emulator::SetButtonHighlight(int kiko, bool pressed) {
		Rect rect{};
		if (!ArchButtonRectByKiko(ModelDefinition, kiko, rect))
			return;
		if (pressed)
			AddButtonHighlight(rect);
		else
			RemoveButtonHighlight(rect);
	}

	void Emulator::SetButtonHighlightBySdlKey(int sdlKey, bool pressed) {
		Rect rect{};
		if (!ArchButtonRectBySdlKey(ModelDefinition, sdlKey, rect))
			return;
		if (pressed)
			AddButtonHighlight(rect);
		else
			RemoveButtonHighlight(rect);
	}

	void Emulator::RunStartupScript() {
		if (argv_map.find("script") == argv_map.end())
			return;
	}

	void Emulator::SetupLuaAPI() {
	}

	void Emulator::SetupInternals() {
		if (!arch::IsBoardModel(ModelDefinition))
			chipset.SetupInternals();
		else
			// Board models keep the built-in CPU idle, but the debugger GUI
			// expects me_mmu to be initialised before it opens its windows.
			chipset.mmu.SetupInternals();
	}

	void Emulator::LoadModelDefition() {
		std::string error;
		const bool loaded = model_resources
			? LoadModelInfoFromResourceStore(*model_resources, ModelDefinition, &error)
			: LoadModelInfoFromFolder(std::filesystem::path(model_path), ModelDefinition, nullptr, &error);
		if (!loaded)
			PANIC("Failed to load model configuration: %s", error.c_str());
	}

	std::string Emulator::GetModelFilePath(std::string relative_path) const {
		if (model_resources) return {};
		return
#ifdef __ANDROID__
		(SDL_AndroidGetExternalStoragePath() / std::filesystem::path(model_path) / relative_path).string();
#else
			(std::filesystem::path(model_path) / relative_path).string();
#endif
	}

	bool Emulator::HasModelResource(const std::string& name) const {
		if (model_resources) return model_resources->Exists(name);
		std::error_code ec;
		return std::filesystem::is_regular_file(GetModelFilePath(name), ec);
	}

	std::vector<std::uint8_t> Emulator::ReadModelResource(const std::string& name) const {
		if (model_resources) return model_resources->Read(name);
		std::ifstream stream(GetModelFilePath(name), std::ios::binary);
		if (!stream) throw std::runtime_error("Cannot open model resource: " + name);
		return {std::istreambuf_iterator<char>{stream}, std::istreambuf_iterator<char>{}};
	}

	void Emulator::WriteModelSessionResource(const std::string& name, const std::vector<std::uint8_t>& data) {
		if (model_resources) {
			model_resources->WriteSession(name, data);
			return;
		}
		std::ofstream stream(GetModelFilePath(name), std::ios::binary);
		if (!stream || !stream.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size())))
			throw std::runtime_error("Cannot write model resource: " + name);
	}

	void Emulator::TimerCallback() {
		const std::lock_guard execution_lock(access_mx);
		if (hardware_id == HW_TI_MULTI_VIEW) {
			const auto elapsed = cycles.GetDelta();
			if (Paused) { frame_cycle_remainder.store(0); return; }
			const auto total = frame_cycle_remainder.load() + elapsed;
			frame_cycle_remainder.store(total % 1000);
			for (Uint64 i = 0; i < total / 1000 && !Paused; ++i) chipset.RunTiMultiViewFrame();
			if (Paused) frame_cycle_remainder.store(0);
			return;
		}
		// std::lock_guard<decltype(access_mx)> access_lock(access_mx);
		if (IsEpsFamily(hardware_id)) {
			constexpr Uint64 cycles_per_eps_frame = 4000;
			const auto cycles_to_emulate = cycles.GetDelta();
			if (Paused) {
				frame_cycle_remainder.store(0, std::memory_order_relaxed);
				eps_timer1_cycle_remainder.store(0, std::memory_order_relaxed);
				return;
			}
			frame_cycle_remainder.fetch_add(cycles_to_emulate, std::memory_order_relaxed);
			Uint64 frames_run = 0;
			while (frame_cycle_remainder.load(std::memory_order_relaxed) >= cycles_per_eps_frame) {
				if (Paused) {
					frame_cycle_remainder.store(0, std::memory_order_relaxed);
					eps_timer1_cycle_remainder.store(0, std::memory_order_relaxed);
					break;
				}
				uint32_t timer1_cycles = 0;
				if (eps_timer1_source_hz != 0) {
					const Uint64 timer1_numerator =
						eps_timer1_cycle_remainder.fetch_add(cycles_per_eps_frame * eps_timer1_source_hz,
							std::memory_order_relaxed) +
						cycles_per_eps_frame * eps_timer1_source_hz;
					timer1_cycles = static_cast<uint32_t>(timer1_numerator / cycles.cycles_per_second);
					eps_timer1_cycle_remainder.store(timer1_numerator % cycles.cycles_per_second,
						std::memory_order_relaxed);
				}
				if (chipset.RunEpsFrame(timer1_cycles)) {
					SetPaused(true);
					frame_cycle_remainder.store(0, std::memory_order_relaxed);
					eps_timer1_cycle_remainder.store(0, std::memory_order_relaxed);
					break;
				}
				frame_cycle_remainder.fetch_sub(cycles_per_eps_frame, std::memory_order_relaxed);
				++frames_run;
			}
			return;
		}

		Uint64 cycles_to_emulate = cycles.GetDelta();
		for (Uint64 ix = 0; ix != cycles_to_emulate; ++ix)
			if (!Paused)
				Tick();
	}

	void Emulator::Repaint() {
		// std::lock_guard<decltype(access_mx)> access_lock(access_mx);
		// SDL_RenderPresent(renderer);
	}
	void Emulator::Frame() {
		// Draws either the plugin architecture core's framebuffer into the LCD
		// rectangle of the model skin, or the built-in chipset. Used at all three
		// Frame() presentation sites so the CG100 appears in the calculator panel
		// of the single main IDE window (no separate SDL window).
		auto draw_core_or_chipset = [this]() {
			if (IEmulatorCore* core = arch_core.load()) {
				// Framebuffer geometry comes from the board descriptor
				// (V_ARCHSEL-03): CG100 396x224, GIII 128x64, future boards
				// data-only. No per-model hardcode.
				const int kFbW = static_cast<int>(arch::FramebufferWidth(arch_descriptor));
				const int kFbH = static_cast<int>(arch::FramebufferHeight(arch_descriptor));
				SDL_Rect lcd{89, 251, 812, 468};
				auto it = ModelDefinition.sprites.find("rsd_pixel");
				if (it != ModelDefinition.sprites.end())
					lcd = it->second.dest;

				if (!arch_lcd_texture || arch_lcd_tex_w != kFbW || arch_lcd_tex_h != kFbH) {
					if (arch_lcd_texture)
						SDL_DestroyTexture(arch_lcd_texture);
					arch_lcd_texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ABGR8888,
						SDL_TEXTUREACCESS_STREAMING, kFbW, kFbH);
					arch_lcd_tex_w = kFbW;
					arch_lcd_tex_h = kFbH;
				}
				if (arch_lcd_texture && arch_framebuffer_fn) {
					// Not static: a descriptor geometry change must resize the
					// buffer, otherwise a second board in one process reads with
					// the first board's row pitch (SYNCPATCH M1 finding).
					const size_t fb_bytes = (size_t)kFbW * (size_t)kFbH * 4u;
					std::vector<unsigned char> fb(fb_bytes);
					if (arch_framebuffer_fn(core, fb.data(), (int)fb_bytes)) {
						SDL_UpdateTexture(arch_lcd_texture, nullptr, fb.data(), kFbW * 4);
						SDL_RenderCopy(renderer, arch_lcd_texture, nullptr, &lcd);
					}
				}
				else {
					ArchFrameInfo finfo{};
					finfo.renderer = renderer;
					finfo.dst_x = lcd.x;
					finfo.dst_y = lcd.y;
					finfo.dst_w = lcd.w;
					finfo.dst_h = lcd.h;
					core->RenderFrame(finfo);
				}
			}
			else {
				chipset.Frame();
			}
		};

		// Serve the casioctl control channel on the UI thread. This lazily
		// starts the local control socket on the first frame and drains queued
		// debugger requests here, where the debugger state is safe to touch.
		ctl::OnFrame(*this);
#if !defined(CASIOEMU_CORE_WEB) && !defined(__EMSCRIPTEN__) && !defined(__ANDROID__) && !defined(TEST_BUILD)
		MaybePostTestClose(*this);
#endif
		if (headless)
			return;
#ifdef SINGLE_WINDOW
		// Single-window builds have no calculator OS window: the debugger owns
		// the only window. Render one complete model frame into an offscreen
		// texture so the Calculator window can present exactly what the old
		// external window showed (face, keys, LCD, status sprites).
		const int tex_w = interface_background.dest.w;
		const int tex_h = interface_background.dest.h;
		static bool logged_geometry = false;
		if (!logged_geometry) {
			logged_geometry = true;
			std::printf("[Calculator] face src %d,%d %dx%d  dest %d,%d %dx%d\n",
				interface_background.src.x, interface_background.src.y,
				interface_background.src.w, interface_background.src.h,
				interface_background.dest.x, interface_background.dest.y,
				interface_background.dest.w, interface_background.dest.h);
		}
		if (!renderer || !interface_texture || tex_w <= 0 || tex_h <= 0)
			return;
		if (!composite_texture || composite_texture_w != tex_w || composite_texture_h != tex_h) {
			if (composite_texture)
				SDL_DestroyTexture(composite_texture);
			Uint32 face_format = SDL_PIXELFORMAT_ARGB8888;
			SDL_QueryTexture(interface_texture, &face_format, nullptr, nullptr, nullptr);
			composite_texture = SDL_CreateTexture(renderer, face_format,
				SDL_TEXTUREACCESS_TARGET, tex_w, tex_h);
			if (composite_texture)
				SDL_SetTextureScaleMode(composite_texture, SDL_ScaleModeNearest);
			composite_texture_w = tex_w;
			composite_texture_h = tex_h;
		}
		if (!composite_texture)
			return;

		SDL_SetRenderTarget(renderer, composite_texture);
		SDL_RenderSetViewport(renderer, nullptr);
		SDL_RenderSetClipRect(renderer, nullptr);
		SDL_RenderSetScale(renderer, 1.0f, 1.0f);
		SDL_SetRenderDrawColor(renderer, 255, 255, 255, 255);
		SDL_RenderClear(renderer);
		if (interface_is_svg && !interface_svg_data.empty()) {
			if (!scaled_interface_texture || scaled_interface_texture_w != tex_w || scaled_interface_texture_h != tex_h) {
				if (scaled_interface_texture)
					SDL_DestroyTexture(scaled_interface_texture);
				scaled_interface_texture = CreateSizedSvgTexture(renderer, interface_svg_data, tex_w, tex_h);
				scaled_interface_texture_w = tex_w;
				scaled_interface_texture_h = tex_h;
			}
			if (scaled_interface_texture)
				SDL_RenderCopy(renderer, scaled_interface_texture, nullptr, nullptr);
		}
		else {
			SDL_Rect src = interface_background.src;
			SDL_SetTextureColorMod(interface_texture, 255, 255, 255);
			SDL_SetTextureAlphaMod(interface_texture, 255);
			SDL_RenderCopy(renderer, interface_texture, &src, nullptr);
		}
		// Peripherals draw in model coordinates (1 px = 1 model pixel).
		draw_core_or_chipset();
		SDL_SetRenderTarget(renderer, nullptr);
		SDL_RenderSetViewport(renderer, nullptr);
		SDL_RenderSetClipRect(renderer, nullptr);
		SDL_RenderSetScale(renderer, 1.0f, 1.0f);
#if defined(__EMSCRIPTEN__) || defined(CASIOEMU_WEB)
		/* The single-window desktop shell presents this composite texture in
		   its Calculator tab. The web build has no ImGui shell (no_dbg=1), so
		   put the face straight on the canvas instead of leaving it blank. */
		{
			extern float g_web_face_zoom;
			int win_w = 0, win_h = 0;
			SDL_GetWindowSize(window, &win_w, &win_h);
			if (win_w > 0 && win_h > 0 && composite_texture) {
				const double scale = std::min(double(win_w) / tex_w, double(win_h) / tex_h) * g_web_face_zoom;
				SDL_Rect dst{};
				dst.w = std::max(1, int(tex_w * scale));
				dst.h = std::max(1, int(tex_h * scale));
				dst.x = (win_w - dst.w) / 2;
				dst.y = (win_h - dst.h) / 2;
				/* UIEvent maps pointer positions from this rectangle into model
				   coordinates. The desktop shell normally sets it; here we own
				   the whole canvas, so it is the face rectangle we just drew. */
				emu_rect = dst;
				SDL_SetRenderDrawColor(renderer, 18, 20, 22, 255);
				SDL_RenderClear(renderer);
				SDL_RenderCopy(renderer, composite_texture, nullptr, &dst);
			}
		}
#endif
		return;
#else
		// std::lock_guard<decltype(access_mx)> access_lock(access_mx);
		const bool board_interface = arch::IsBoardModel(ModelDefinition) &&
			interface_background.dest.w > 0 && interface_background.dest.h > 0;
		if (board_interface) {
			int w, h;
			SDL_GetWindowSize(window, &w, &h);
			auto wf = (double)w / interface_background.dest.w;
			auto hf = (double)h / interface_background.dest.h;
			auto uf = std::min(wf, hf);
			SDL_Rect dest{};
			dest.w = std::max(1, static_cast<int>(interface_background.dest.w * uf));
			dest.h = std::max(1, static_cast<int>(interface_background.dest.h * uf));
			dest.x = (w - dest.w) / 2;
			dest.y = (h - dest.h) / 2;

			bool face_available = true;
			if (interface_is_svg) {
				if (!scaled_interface_texture || scaled_interface_texture_w != dest.w || scaled_interface_texture_h != dest.h) {
					if (scaled_interface_texture)
						SDL_DestroyTexture(scaled_interface_texture);
					scaled_interface_texture = CreateSizedSvgTexture(renderer, interface_svg_data, dest.w, dest.h);
					scaled_interface_texture_w = dest.w;
					scaled_interface_texture_h = dest.h;
				}
				face_available = scaled_interface_texture != nullptr;
			}

			if (face_available) {
				SDL_SetRenderTarget(renderer, nullptr);
				SDL_RenderSetViewport(renderer, nullptr);
				SDL_RenderSetClipRect(renderer, nullptr);
				SDL_RenderSetScale(renderer, 1.0f, 1.0f);
#ifndef SINGLE_WINDOW
				SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
				SDL_RenderClear(renderer);
#endif
				if (interface_is_svg) {
					SDL_SetTextureColorMod(scaled_interface_texture, 255, 255, 255);
					SDL_SetTextureAlphaMod(scaled_interface_texture, 255);
					SDL_RenderCopy(renderer, scaled_interface_texture, nullptr, &dest);
				}
				else {
					SDL_SetRenderDrawColor(renderer, 255, 255, 255, 255);
					SDL_RenderFillRect(renderer, &dest);
					SDL_SetTextureColorMod(interface_texture, 255, 255, 255);
					SDL_SetTextureAlphaMod(interface_texture, 255);
					SDL_Rect tmp = interface_background.src;
					SDL_RenderCopy(renderer, interface_texture, &tmp, &dest);
				}

				SDL_Rect old_viewport{};
				float old_scale_x = 1.0f, old_scale_y = 1.0f;
				SDL_RenderGetViewport(renderer, &old_viewport);
				SDL_RenderGetScale(renderer, &old_scale_x, &old_scale_y);
				SDL_RenderSetViewport(renderer, &dest);
				SDL_RenderSetScale(renderer, static_cast<float>(uf), static_cast<float>(uf));
				draw_core_or_chipset();
				SDL_RenderSetScale(renderer, old_scale_x, old_scale_y);
				SDL_RenderSetViewport(renderer, &old_viewport);
				emu_rect = dest;
				Repaint();
				return;
			}
		}

		const int render_target_w = interface_background.dest.w;
		const int render_target_h = interface_background.dest.h;

		// create texture `tx` with the same format as `interface_texture`
		Uint32 format;
		SDL_QueryTexture(interface_texture, &format, nullptr, nullptr, nullptr);
		SDL_Texture* tx = SDL_CreateTexture(renderer, format, SDL_TEXTUREACCESS_TARGET, render_target_w, render_target_h);

		// render on `tx`
		SDL_SetRenderTarget(renderer, tx);
		SDL_SetRenderDrawColor(renderer, 255, 255, 255, 255);
		SDL_RenderClear(renderer);
		SDL_SetTextureColorMod(interface_texture, 255, 255, 255);
		SDL_SetTextureAlphaMod(interface_texture, 255);
		SDL_Rect tmp = interface_background.src;
		SDL_RenderCopy(renderer, interface_texture, &tmp, nullptr);
		draw_core_or_chipset();

		// resize and copy `tx` to screen
		SDL_SetRenderTarget(renderer, nullptr);
		SDL_RenderSetViewport(renderer, nullptr);
		SDL_RenderSetClipRect(renderer, nullptr);
		SDL_RenderSetScale(renderer, 1.0f, 1.0f);
#ifndef SINGLE_WINDOW
		SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
		SDL_RenderClear(renderer);
#endif
		int w, h;
		SDL_GetWindowSize(window, &w, &h);
		auto wf = (double)w / render_target_w;
		auto hf = (double)h / render_target_h;
		auto uf = std::min(wf, hf);
		SDL_Rect dest{};
		dest.w = render_target_w * uf;
		dest.h = render_target_h * uf;
		dest.x = (w - dest.w) / 2;
		dest.y = (h - dest.h) / 2; // Centre it
		SDL_RenderCopy(renderer, tx, nullptr, &dest);
		emu_rect = dest;
		SDL_DestroyTexture(tx);
		Repaint();
#endif
	}

	void Emulator::WindowResize(int _width, int _height) {
		composite_dirty.store(true, std::memory_order_release);
	}

	void Emulator::Tick() {
		// A plugin architecture core must never touch the built-in chipset: its
		// peripherals were never initialised for this model. The old 16 ms gate
		// capped the SH4 core at ~30 M cycles/s; with the 200 MIPS CG100 budget
		// only yield 1 ms between slices, so the core runs at full speed while
		// access_mx is briefly released for the UI thread.
		if (IEmulatorCore* core = arch_core.load()) {
			const Uint32 now = SDL_GetTicks();
			if (now - last_arch_tick_ms >= 1) {
				last_arch_tick_ms = now;
				core->Tick();
			}
			return;
		}
		chipset.Tick();
	}

	bool Emulator::Running() {
		// Process-wide quit request (control channel/test harness). Every
		// emulator reports stopped so the primary main loop leaves even when a
		// secondary session happened to own the control channel.
		return running && !QuitRequested();
	}

	void Emulator::RequestQuit() {
		RequestProcessQuit();
		// Stop promptly, then let the main loop perform the actual session
		// teardown. The shell-owned loop also waits for session::Count() == 0,
		// so Running() alone is not enough to leave it.
		PostShutdownEvent();
	}

	bool Emulator::GetPaused() {
		return Paused.load(std::memory_order_relaxed);
	}

	void Emulator::StopAndJoin() {
		// SDL timers hold a raw `this` and call chipset.EmulatorTick() on the
		// SDL timer thread. Remove them before the session/chipset goes away.
		for (SDL_TimerID timer : sdl_timers)
			SDL_RemoveTimer(timer);
		sdl_timers.clear();
		running = false;
		if (tick_thread && tick_thread->joinable())
			tick_thread->join();
		delete tick_thread;
		tick_thread = nullptr;
		// Join peripheral workers too: a session host may release this Emulator
		// at process exit without running its destructor, and a live LCD worker
		// would then lock process statics during static destruction.
		chipset.StopWorkerThreads();
	}

	void Emulator::Shutdown(bool notify_main_loop) {
		// std::lock_guard<decltype(access_mx)> access_lock(access_mx);

		ctl::OnShutdown(*this);
		for (SDL_TimerID timer : sdl_timers)
			SDL_RemoveTimer(timer);
		sdl_timers.clear();
		running = false;
		// Stop the LCD/screen worker here rather than only in ~Screen: shutdown
		// is the point where the owning session is going away, and it must be
		// deterministic even if the Emulator itself is never destroyed.
		chipset.StopWorkerThreads();
#if !defined(CASIOEMU_CORE_WEB) && !defined(__EMSCRIPTEN__) && !defined(__ANDROID__) && !defined(TEST_BUILD)
		// SDL_QUIT / the red close button request a whole-process teardown via
		// the main-loop event. Closing one tab must not do that: the remaining
		// sessions (or Welcome) stay alive.
		if (notify_main_loop && IsPrimarySession(*this))
			PostShutdownEvent();
#endif
	}

	void Emulator::ResetToMainMenu() {
		// Architecture-core models (e.g. fx-CG100 / SH4) never set up the
		// built-in chipset, so chipset.Reset() below would touch uninitialised
		// state and leave the calculator apparently unchanged. Reboot through
		// the core so it restarts from its reset vector. This single guard
		// covers every ResetToMainMenu() caller (Settings/Run state, Shell,
		// Wiz toolchain, Ui) without changing behaviour for built-in models.
		if (HasArchitectureCore()) {
			ArchReboot();
			return;
		}
		// Stop the worker between two instructions, reset the chipset and let the
		// CPU boot again.  The user keeps every debugger window; only the
		// emulated calculator goes back to its home screen.
		const bool was_paused = Paused.load(std::memory_order_relaxed);
		Paused.store(true, std::memory_order_relaxed);
		{
			std::lock_guard<casioemu::FairRecursiveMutex> lock(access_mx);
			chipset.Reset();
			cycles.Reset();
		}
		Paused.store(was_paused, std::memory_order_relaxed);
	}

	void Emulator::ExecuteCommand(std::string command) {
	}

	void Emulator::SetPaused(bool _paused) {
		const std::lock_guard execution_lock(access_mx);
		if (!_paused && chipset.t4x && chipset.t4x->LastDebugStop().stopped())
			chipset.t4x->RequestContinue();
		Paused.store(_paused, std::memory_order_relaxed);
	}

	void Emulator::Cycles::Setup(Uint64 _cycles_per_second, unsigned int _timer_interval) {
		ticks_now = 0;
		cycles_emulated = 0;
		cycles_per_second = _cycles_per_second;
		timer_interval = _timer_interval;
	}

	void Emulator::Cycles::Reset() {
		ticks_now = 0;
		cycles_emulated = 0;
	}

	Uint64 Emulator::Cycles::GetDelta() {
		ticks_now += timer_interval;
		Uint64 cycles_to_have_been_emulated_by_now = ticks_now * cycles_per_second / 1000;
		Uint64 diff = cycles_to_have_been_emulated_by_now - cycles_emulated;
		cycles_emulated = cycles_to_have_been_emulated_by_now;
		return diff;
	}

	SDL_Renderer* Emulator::GetRenderer() {
		return renderer;
	}

	SDL_Texture* Emulator::GetInterfaceTexture() {
		return interface_texture;
	}

	unsigned int Emulator::GetCyclesPerSecond() {
		return cycles.cycles_per_second;
	}

	void Emulator::SetClockSpeed(float speed) {
		const std::lock_guard execution_lock(access_mx);
		cycles.Setup((unsigned int)(cycles_per_second * speed), timer_interval);
		frame_cycle_remainder.store(0, std::memory_order_relaxed);
		eps_timer1_cycle_remainder.store(0, std::memory_order_relaxed);
	}

	FairRecursiveMutex::FairRecursiveMutex() : holding{}, recursive_count{} {
	}

	FairRecursiveMutex::~FairRecursiveMutex() {
		assert(0 == recursive_count);
	}

	void FairRecursiveMutex::lock() {
		std::unique_lock<std::mutex> lock(m);
		assert((holding == std::thread::id{}) == (recursive_count == 0));
		if (holding == std::this_thread::get_id()) {
			++recursive_count;
			return;
		}
		if (holding != std::thread::id{} or not waiting.empty()) {
			waiting.emplace();
			auto& c = waiting.back();
			c.wait(lock, [&] {
				assert(not waiting.empty());
				assert((holding == std::thread::id{}) == (recursive_count == 0));
				return recursive_count == 0 && &waiting.front() == &c;
				});
			waiting.pop();
		}
		assert(holding == std::thread::id{});
		assert(recursive_count == 0);
		holding = std::this_thread::get_id();
		recursive_count = 1;
	}

	void FairRecursiveMutex::unlock() {
		std::lock_guard<std::mutex> lock(m);
		assert(holding == std::this_thread::get_id());
		assert(recursive_count > 0);
		--recursive_count;
		if (recursive_count == 0) {
			holding = {};
			if (not waiting.empty())
				waiting.front().notify_one(); // the notify_one must be called while m is locked, otherwise the condition variable might be destroyed (as noted on https://en.cppreference.com/w/cpp/thread/condition_variable/notify_one)
		}
	}
} // namespace casioemu
