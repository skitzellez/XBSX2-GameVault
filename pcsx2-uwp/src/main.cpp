// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "pcsx2/PrecompiledHeader.h"

#include "UWPHost.h"
#include "UWPKeyboard.h"
#include "GameVaultHost.h"

#include "pcsx2/CDVD/CDVDcommon.h"
#include "pcsx2/CDVD/GvNetFileReader.h"
#include "pcsx2/ImGui/FullscreenUI.h"
#include "pcsx2/ImGui/ImGuiManager.h"
#include "pcsx2/Input/InputManager.h"
#include "pcsx2/MTGS.h"
#include "pcsx2/SIO/Pad/Pad.h"
#include "pcsx2/SIO/Pad/PadDualshock2.h"
#include "pcsx2/VMManager.h"

#include <windows.h>
#include <chrono>
#include <cstdio>
#include <thread>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.ApplicationModel.Activation.h>
#include <winrt/Windows.ApplicationModel.Core.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Gaming.Input.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.UI.Input.h>

#define SDL_MAIN_HANDLED
#include <SDL3/SDL_main.h>

#include "imgui.h"

using namespace winrt;
using namespace Windows::ApplicationModel::Core;
using namespace Windows::UI::Core;

// A launcher in the package may start XBSX2 from this module (XBSX2TopMain, beside wWinMain) and pass this table.
// Needs proper testing on more games (AI-assisted).
struct Xbsx2BaseApi
{
	uint32_t size, version;
	void (*log)(const wchar_t* line);
	const char* (*av_version_info)();
	const wchar_t* local_folder;
	uint8_t* top_base;
	uint64_t top_size;
	const wchar_t* top_version;
	const wchar_t* top_from;
	void (*mark_good)();
	void (*set_crash_filter)(long (*filter)(void* exception_pointers));
};
static const Xbsx2BaseApi* s_base = nullptr;

// how the last run ended (LocalState\run_state.txt): running, closed, suspended or crashed
static void WriteRunState(const char* state)
{
	try
	{
		const std::wstring path = std::wstring(winrt::Windows::Storage::ApplicationData::Current().LocalFolder().Path()) + L"\\run_state.txt";
		if (FILE* f = _wfopen(path.c_str(), L"w"))
		{
			std::fputs(state, f);
			std::fclose(f);
		}
	}
	catch (...)
	{
	}
}

static void StartedFromLauncher()
{
	WriteRunState("running");
	if (!s_base || s_base->version < 2)
		return;
	if (s_base->set_crash_filter) // Windows skips a filter in this module then
		s_base->set_crash_filter([](void*) -> long {
			WriteRunState("crashed");
			return EXCEPTION_CONTINUE_SEARCH;
		});
	if (s_base->log && s_base->top_version)
		s_base->log((std::wstring(L"XBSX2 ") + s_base->top_version + L" started").c_str());
	std::thread([] {
		std::this_thread::sleep_for(std::chrono::seconds(45));
		if (s_base->mark_good)
			s_base->mark_good();
	}).detach();
}

struct App : implements<App, IFrameworkViewSource, IFrameworkView>
{
	winrt::hstring m_launchOnExit;
	bool m_initialized = false;
	std::optional<VMBootParameters> m_autoboot;
	std::string m_home; // Game Vault's folder on the games drive (see GameVaultHost::UseHome)
	bool m_fps = false;
	bool m_fsr = false; // fsr=1: Game Vault's Sharper picture (GameVaultHost::UseSharper)
	int m_fsrPct = 0; // fsrs=<percent>: Game Vault's FSR strength
	bool m_online = false; // ps2online=1: Game Vault's Play Online (GameVaultHost::UseOnline)

	IFrameworkView CreateView()
	{
		return *this;
	}

	void Initialize(CoreApplicationView const& v)
	{
		v.Activated({this, &App::OnActivate});
		CoreApplication::Suspending([](auto&&, auto&&) {
			WriteRunState("suspended");
			UWPHost::SaveSettings();
		});

		namespace WGI = winrt::Windows::Gaming::Input;

		const char* error;
		if (!VMManager::PerformEarlyHardwareChecks(&error))
		{
			// Reuse QtHost's translation for the startup error title.
			Host::ReportErrorAsync(TRANSLATE_SV("QtHost", "Startup Error"), error);
			return;
		}

		m_initialized = true;

		if (winrt::try_get_activation_factory<WGI::RawGameController>())
		{
			WGI::RawGameController::RawGameControllerAdded(
				[](auto&&, const WGI::RawGameController raw_game_controller) {
					Host::RunOnCPUThread([]() { InputManager::ReloadDevices(); });
				});

			WGI::RawGameController::RawGameControllerRemoved(
				[](auto&&, const WGI::RawGameController raw_game_controller) {
					Host::RunOnCPUThread([]() { InputManager::ReloadDevices(); });
				});
		}
	}

	void OnActivate(const winrt::Windows::ApplicationModel::Core::CoreApplicationView&,
		const winrt::Windows::ApplicationModel::Activation::IActivatedEventArgs& args)
	{
		CoreWindow::GetForCurrentThread().Activate();
		if (!m_initialized)
			return;

		std::stringstream filePath;

		if (args.Kind() == Windows::ApplicationModel::Activation::ActivationKind::Protocol)
		{
			auto protocolActivatedEventArgs{
				args.as<Windows::ApplicationModel::Activation::ProtocolActivatedEventArgs>()};
			auto query = protocolActivatedEventArgs.Uri().QueryParsed();
			m_fsr = false; // each link says it again (off sends nothing)
			m_fsrPct = 0;

			for (uint32_t i = 0; i < query.Size(); i++)
			{
				auto arg = query.GetAt(i);

				// Parse the command line from the protocol URI.
				if (arg.Name() == winrt::hstring(L"cmd"))
				{
					std::string argVal = winrt::to_string(arg.Value());

					// Strip the executable from the cmd argument.
					if (argVal.rfind("xbsx2.exe", 0) == 0)
					{
						argVal = argVal.substr(10, argVal.length());
					}

					std::istringstream iss(argVal);
					std::string s;
					bool first = true;

					// Keep backslashes in quoted paths.
					while (iss >> std::quoted(s, '"', (char)0))
					{
						if (!first)
							filePath << ' ';
						first = false;
						filePath << s;
					}
				}
				else if (arg.Name() == winrt::hstring(L"netcred"))
				{
					// Game Vault: the one-time sign-in for a game on a network share (GvNetFileReader.h)
					GvNetFileReader::SetCredFile(winrt::to_string(arg.Value()));
				}
				else if (arg.Name() == winrt::hstring(L"home"))
				{
					m_home = winrt::to_string(arg.Value());
				}
				else if (arg.Name() == winrt::hstring(L"fps"))
				{
					m_fps = arg.Value() == L"1";
				}
				else if (arg.Name() == winrt::hstring(L"fsr"))
				{
					m_fsr = arg.Value() == L"1";
				}
				else if (arg.Name() == winrt::hstring(L"ps2online"))
				{
					m_online = arg.Value() == L"1";
				}
				else if (arg.Name() == winrt::hstring(L"fsrs"))
				{
					m_fsrPct = _wtoi(arg.Value().c_str());
				}
				else if (arg.Name() == winrt::hstring(L"launchOnExit"))
				{
					// Return to the launching frontend on exit.
					m_launchOnExit = arg.Value();
				}
			}
		}

		// Game Vault: App type "App" (Dev Home) gives only 1 GB, and games run out of memory and close. Started by
		// Game Vault with that little: straight back to it with "from=lowmem-xbsx2", which says on the TV what to
		// change.
		if (std::wstring_view(m_launchOnExit).rfind(L"gamevault:", 0) == 0 &&
			Windows::System::MemoryManager::AppMemoryUsageLimit() < (2048ull << 20))
		{
			Windows::System::Launcher::LaunchUriAsync(Windows::Foundation::Uri(L"gamevault:?from=lowmem-xbsx2"))
				.Completed([](auto&&, auto&&) { CoreApplication::Exit(); });
			return;
		}

		std::string gamePath = filePath.str();
		if (!gamePath.empty())
		{
			VMBootParameters params;
			// "disc:" instead of a file: play the disc in the console's own drive
			if (gamePath.rfind("disc:", 0) == 0)
				params.source_type = CDVD_SourceType::Disc;
			// "smb://...": a disc image on a network share, never a file the console can see
			else if (GvNetFileReader::IsNetPath(gamePath))
				params.source_type = CDVD_SourceType::Iso;
			params.filename = std::move(gamePath);
			if (g_emu_thread)
				BootGame(std::move(params));
			else
				m_autoboot = std::move(params);
		}
	}

	// Game Vault's folders are set on the CPU thread before the game starts; a game already running is left alone
	void BootGame(VMBootParameters params)
	{
		Host::RunOnCPUThread([params = std::move(params), home = m_home, fps = m_fps, fsr = m_fsr, fsrPct = m_fsrPct, online = m_online]() mutable {
			if (VMManager::HasValidVM())
				return;
			GameVaultHost::UseHome(home, fps);
			GameVaultHost::UseSharper(fsr, fsrPct);
			GameVaultHost::UseOnline(online);
			g_emu_thread->startVM(std::move(params));
		});
	}

	void Load(hstring const&)
	{
	}

	void Uninitialize()
	{
	}

	// Game Vault test hook (like Xenia's): gv_press.txt in LocalState, read once and deleted, presses player 1's
	// buttons so console tests can walk game menus without a controller. Steps split by '-': a button name
	// (cross circle square triangle start select up down left right l1 l2 r1 r2 l3 r3, a/b/x/y = cross/circle/
	// square/triangle), "<button>=<ms>" holds it, a plain number waits that many ms.
	static void RunGameVaultPresses()
	{
		const std::wstring f = std::wstring(Windows::Storage::ApplicationData::Current().LocalFolder().Path()) + L"\\gv_press.txt";
		std::FILE* fp = _wfopen(f.c_str(), L"rb");
		if (!fp)
			return;
		std::string text;
		char buf[512];
		size_t n;
		while ((n = std::fread(buf, 1, sizeof(buf), fp)) > 0)
			text.append(buf, n);
		std::fclose(fp);
		DeleteFileW(f.c_str());
		Console.WriteLn("Game Vault: test presses: %s", text.c_str());
		std::thread([text]() {
			static const std::pair<const char*, u32> names[] = {
				{"up", PadDualshock2::PAD_UP}, {"right", PadDualshock2::PAD_RIGHT}, {"down", PadDualshock2::PAD_DOWN},
				{"left", PadDualshock2::PAD_LEFT}, {"triangle", PadDualshock2::PAD_TRIANGLE}, {"y", PadDualshock2::PAD_TRIANGLE},
				{"circle", PadDualshock2::PAD_CIRCLE}, {"b", PadDualshock2::PAD_CIRCLE}, {"cross", PadDualshock2::PAD_CROSS},
				{"a", PadDualshock2::PAD_CROSS}, {"square", PadDualshock2::PAD_SQUARE}, {"x", PadDualshock2::PAD_SQUARE},
				{"select", PadDualshock2::PAD_SELECT}, {"start", PadDualshock2::PAD_START}, {"l1", PadDualshock2::PAD_L1},
				{"l2", PadDualshock2::PAD_L2}, {"r1", PadDualshock2::PAD_R1}, {"r2", PadDualshock2::PAD_R2},
				{"l3", PadDualshock2::PAD_L3}, {"r3", PadDualshock2::PAD_R3}};
			size_t pos = 0;
			while (pos <= text.size())
			{
				size_t end = text.find('-', pos);
				if (end == std::string::npos)
					end = text.size();
				std::string step = text.substr(pos, end - pos);
				pos = end + 1;
				while (!step.empty() && std::isspace(static_cast<unsigned char>(step.back())))
					step.pop_back();
				if (step.empty())
					continue;
				if (std::isdigit(static_cast<unsigned char>(step[0])))
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(std::atoi(step.c_str())));
					continue;
				}
				int hold = 150;
				const size_t eq = step.find('=');
				if (eq != std::string::npos)
				{
					hold = std::atoi(step.c_str() + eq + 1);
					step.resize(eq);
				}
				for (const auto& [name, bind] : names)
				{
					if (step == name)
					{
						Pad::SetControllerState(0, bind, 1.0f);
						std::this_thread::sleep_for(std::chrono::milliseconds(hold));
						Pad::SetControllerState(0, bind, 0.0f);
						std::this_thread::sleep_for(std::chrono::milliseconds(150));
						break;
					}
				}
			}
		}).detach();
	}

	// Game Vault 12-07 (bizzle6791 10-28: one combo back to Game Vault in every emulator): Menu + LB + RB held for
	// 2 seconds on any controller ends the game; the app then opens Game Vault (launchOnExit). Test hook: gv_leave.txt
	// in LocalState, deleted, does the same.
	void PollGameVaultLeave()
	{
		using namespace std::chrono;
		static steady_clock::time_point since{}, poll{}, file_poll{};
		static bool asked = false;
		const auto now = steady_clock::now();
		if (asked || now - poll < milliseconds(100))
			return;
		poll = now;
		bool held = false;
		try
		{
			using winrt::Windows::Gaming::Input::GamepadButtons;
			const auto want = GamepadButtons::Menu | GamepadButtons::LeftShoulder | GamepadButtons::RightShoulder;
			for (const auto& pad : winrt::Windows::Gaming::Input::Gamepad::Gamepads())
			{
				const auto b = pad.GetCurrentReading().Buttons;
				held |= (b & want) == want && (b & GamepadButtons::View) != GamepadButtons::View;
			}
		}
		catch (...)
		{
		}
		bool leave = false;
		if (!held)
			since = {};
		else if (since == steady_clock::time_point{})
			since = now;
		else if (now - since >= seconds(2))
			leave = true;
		if (now - file_poll >= seconds(1))
		{
			file_poll = now;
			const std::wstring f = std::wstring(Windows::Storage::ApplicationData::Current().LocalFolder().Path()) + L"\\gv_leave.txt";
			if (DeleteFileW(f.c_str()))
				leave = true;
			RunGameVaultPresses();
		}
		if (leave)
		{
			asked = true;
			Console.WriteLn("Game Vault: Menu + LB + RB held, back to Game Vault");
			Host::RequestExitApplication(false);
		}
	}

	void Run()
	{
		if (m_initialized)
			m_initialized = UWPHost::InitializeConfig();

		// Start up the CPU thread.
		if (m_initialized && EmuThread::start())
		{
			if (m_autoboot)
			{
				BootGame(std::move(m_autoboot.value()));
				m_autoboot.reset();
			}
		}
		// This doesn't return until we exit.
		for (;;)
		{
			const bool dialog_pending = UWPHost::ProcessPendingEvents();
			const bool cpu_running = g_emu_thread && g_emu_thread->isRunning();
			if (!cpu_running && !dialog_pending)
				break;
			UWPHost::ProcessUIEvents();
			PollGameVaultLeave();
		}
		// Shutting down.
		UWPHost::Shutdown();

		if (!m_launchOnExit.empty())
		{
			Windows::System::Launcher::LaunchUriAsync(Windows::Foundation::Uri(m_launchOnExit)).Completed([](auto&&, auto&&) { CoreApplication::Exit(); });
		}
		else
		{
			CoreApplication::Exit();
		}
	}

	void SetWindow(CoreWindow const& window)
	{
		UWPHost::SetWindow(window);
		window.Closed([](auto&&, auto&&) {
			WriteRunState("closed");
			Host::RequestExitApplication(false);
		});
		const auto navigation = Windows::UI::Core::SystemNavigationManager::GetForCurrentView();
		navigation.BackRequested([](auto&&, const BackRequestedEventArgs& args) { args.Handled(true); });

		window.CharacterReceived({this, &App::OnKeyInput});
		window.KeyDown({this, &App::OnKeyDown});
		window.KeyUp({this, &App::OnKeyUp});
		window.PointerMoved({this, &App::OnPointerMoved});
		window.PointerPressed({this, &App::OnPointerPressed});
		window.PointerReleased({this, &App::OnPointerReleased});
		window.PointerWheelChanged({this, &App::OnPointerWheelChanged});
		window.SizeChanged({this, &App::OnSizeChanged});
	}

	void OnKeyInput(const IInspectable&, const winrt::Windows::UI::Core::CharacterReceivedEventArgs& args)
	{
		if (args.KeyCode() == L'\b')
			return;

		if (ImGuiManager::WantsTextInput())
		{
			MTGS::RunOnGSThread([c = args.KeyCode()]() {
				if (!ImGui::GetCurrentContext())
					return;

				ImGui::GetIO().AddInputCharacter(c);
			});
		}
	}

	void OnKeyDown(const IInspectable&, const winrt::Windows::UI::Core::KeyEventArgs& args)
	{
		if (args.KeyStatus().WasKeyDown)
			return;

		const u32 key = static_cast<u32>(args.VirtualKey());
		// Ignore keys without a binding name.
		if (!UWPKeyboard::IsValidKey(key))
			return;

		Host::RunOnCPUThread([key]() {
			InputManager::InvokeEvents(InputManager::MakeHostKeyboardKey(key), 1.0f);
		});
	}

	void OnKeyUp(const IInspectable&, const winrt::Windows::UI::Core::KeyEventArgs& args)
	{
		const u32 key = static_cast<u32>(args.VirtualKey());
		// Ignore keys without a binding name.
		if (!UWPKeyboard::IsValidKey(key))
			return;

		Host::RunOnCPUThread([key]() {
			InputManager::InvokeEvents(InputManager::MakeHostKeyboardKey(key), 0.0f);
		});
	}

	void OnPointerMoved(const IInspectable&, const winrt::Windows::UI::Core::PointerEventArgs& args)
	{
		if (UWPHost::IsRelativeMouseMode())
			return;

		const auto pos = args.CurrentPoint().Position();
		const float scale = UWPHost::GetDisplayScale();
		const float x = pos.X * scale;
		const float y = pos.Y * scale;

		Host::RunOnCPUThread([x, y]() {
			InputManager::UpdatePointerAbsolutePosition(0, x, y);
		});
	}

	void OnPointerButton(const winrt::Windows::UI::Core::PointerEventArgs& args, bool pressed)
	{
		using winrt::Windows::UI::Input::PointerUpdateKind;
		const PointerUpdateKind kind = args.CurrentPoint().Properties().PointerUpdateKind();

		u32 button = 0;
		switch (kind)
		{
			case PointerUpdateKind::LeftButtonPressed:
			case PointerUpdateKind::LeftButtonReleased:
				button = 0;
				break;
			case PointerUpdateKind::RightButtonPressed:
			case PointerUpdateKind::RightButtonReleased:
				button = 1;
				break;
			case PointerUpdateKind::MiddleButtonPressed:
			case PointerUpdateKind::MiddleButtonReleased:
				button = 2;
				break;
			default:
				return;
		}

		Host::RunOnCPUThread([button, pressed]() {
			InputManager::InvokeEvents(InputManager::MakePointerButtonKey(0, button), pressed ? 1.0f : 0.0f);
		});
	}

	void OnPointerPressed(const IInspectable&, const winrt::Windows::UI::Core::PointerEventArgs& args)
	{
		OnPointerButton(args, true);
	}

	void OnPointerReleased(const IInspectable&, const winrt::Windows::UI::Core::PointerEventArgs& args)
	{
		OnPointerButton(args, false);
	}

	void OnPointerWheelChanged(const IInspectable&, const winrt::Windows::UI::Core::PointerEventArgs& args)
	{
		const float wheel_delta = static_cast<float>(args.CurrentPoint().Properties().MouseWheelDelta()) / 120.0f;
		if (wheel_delta == 0.0f)
			return;

		Host::RunOnCPUThread([wheel_delta]() {
			InputManager::UpdatePointerRelativeDelta(0, InputPointerAxis::WheelY, wheel_delta);
		});
	}

	void OnSizeChanged(const IInspectable&, const WindowSizeChangedEventArgs&)
	{
		UWPHost::UpdateWindowSize();
	}
};

extern "C" void uwp_redirect_file_apis_startup(void);

int __stdcall wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
	// disc images on any USB drive (FAT32 / exFAT too): file calls go through the broker (UWPFileRedirect.cpp)
	uwp_redirect_file_apis_startup();
	SDL_SetMainReady();

	winrt::init_apartment();
	StartedFromLauncher();

	CoreApplication::Run(make<App>());

	winrt::uninit_apartment();
	return 0;
}

extern "C" __declspec(dllexport) int XBSX2TopMain(const Xbsx2BaseApi* api)
{
	s_base = api;
	return wWinMain(nullptr, nullptr, nullptr, 0);
}
