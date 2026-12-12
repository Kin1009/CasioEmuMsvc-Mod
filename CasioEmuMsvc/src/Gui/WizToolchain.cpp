// WizToolchain.cpp - the Wiz / CWiz IDE window.
//
// The emulator links the Wiz toolchain in-process (`third_party/wiz`, the static
// library `wizcore`), so this window can compile a program, show the diagnostics
// and load the resulting image into the running model without spawning anything.
//
// Layout (mirrors the Rop Compiler window):
//   toolbar      target / language / file choosers and Build / Lint actions
//   left panel   the editor (TextEditor) with the cursor position
//   right panel  the log of the last build: ROM size, RAM used, notes
//   bottom       the diagnostics with their line and column
//
// The Wiz language is described in the Wiz repository (`docs/GUIDE.md`).
#include "WizToolchain.h"

#include "WizEditorPanel.hpp"

#include "Chipset/Chipset.hpp"
#include "Chipset/ePSCpu.h"
#include "Ext/RomPackage.h"
#include "Ext/SysDialog.h"
#include "ModelConfig.h"
#include "Shell/Shell.h"

bool g_shellBuildRequest = false;
bool g_shellBuildRunRequest = false;

#include <SDL.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "build.hpp"
#include "common.hpp"
#include "cpre.hpp"
#include "cwlink.hpp"
#include "lint.hpp"
#include "patch.hpp"
#include "rop.hpp"
#include "targets.hpp"
#include "version.hpp"
#include "wiz.hpp"
#include "imgui/TextEditor.h"
#include "Ui.hpp"

namespace {

// Aliases keep the build pipeline untouched while the shared header owns the
// RSC language and the diagnostic palette (both are reused by RscEditor.cpp).
using Sev = casioemu::wizui::DiagSeverity;
using Diag = casioemu::wizui::SourceDiag;

bool SourceHasCwapp(const std::string& src) {
	size_t pos = 0;
	while (pos <= src.size()) {
		size_t end = src.find('\n', pos);
		if (end == std::string::npos)
			end = src.size();
		const std::string line = src.substr(pos, end - pos);
		const size_t b = line.find_first_not_of(" \t");
		if (b != std::string::npos && line.compare(b, 6, "#cwapp") == 0 &&
			(line.size() == b + 6 || line[b + 6] == ' ' || line[b + 6] == '\t'))
			return true;
		if (end == src.size())
			break;
		pos = end + 1;
	}
	return false;
}

// `#slot n` in a CWiz source: the menu slot the author chose.  0 when absent.
int SourceMenuSlot(const std::string& src) {
	size_t pos = 0;
	while (pos <= src.size()) {
		size_t end = src.find('\n', pos);
		if (end == std::string::npos)
			end = src.size();
		const std::string line = src.substr(pos, end - pos);
		const size_t b = line.find_first_not_of(" \t");
		if (b != std::string::npos && line.compare(b, 5, "#slot") == 0 &&
			(line.size() == b + 5 || line[b + 5] == ' ' || line[b + 5] == '\t')) {
			char* e = nullptr;
			const long n = std::strtol(line.c_str() + b + 5, &e, 10);
			if (e && n >= 1 && n <= 12)
				return static_cast<int>(n);
		}
		if (end == src.size())
			break;
		pos = end + 1;
	}
	return 0;
}

// ---------------------------------------------------------------- data files
// runtime.asm and the boot templates are read from disk at build time. Prefer an
// env override, then the app bundle's Resources/wiz (installed by CMake), then
// the vendored tree the binary was built from.
std::string WizDataDir() {
	if (const char* env = std::getenv("WIZ_DATA_DIR"))
		if (*env)
			return env;
	if (const char* base = SDL_GetBasePath()) {
		const std::filesystem::path b(base);
		const std::filesystem::path candidates[] = {
			b / "wiz",
			b / ".." / "Resources" / "wiz",
		};
		for (const auto& c : candidates) {
			std::error_code ec;
			if (std::filesystem::is_regular_file(c / "runtime.asm", ec))
				return c.lexically_normal().string();
		}
	}
#ifdef CASIOEMU_WIZ_DATA_DIR
	return CASIOEMU_WIZ_DATA_DIR;
#else
	return "compiler";
#endif
}

std::string BundledExamplesDir() {
	if (const char* env = std::getenv("WIZ_DATA_DIR")) {
		if (*env) {
			std::filesystem::path candidate = std::filesystem::path(env) / "examples";
			std::error_code ec;
			if (std::filesystem::is_directory(candidate, ec))
				return candidate.string();
		}
	}
	if (const char* base = SDL_GetBasePath()) {
		const std::filesystem::path b(base);
		const std::filesystem::path candidates[] = {
			b / "wiz" / "examples",
			b / ".." / "Resources" / "wiz" / "examples",
		};
		for (const auto& c : candidates) {
			std::error_code ec;
			if (std::filesystem::is_directory(c, ec))
				return c.lexically_normal().string();
		}
	}
	return (std::filesystem::path(WizDataDir()) / "examples").string();
}

// cwapplink patches a pristine fx-580VN X image.  The running model may be a
// session image from Build & Run (or a custom model pointing at an already
// patched ROM), whose mode hooks no longer match the linker signatures.
std::string BundledStock580Path() {
	if (const char* base = SDL_GetBasePath()) {
		const std::filesystem::path b(base);
		const std::filesystem::path candidates[] = {
			b / "models" / "fx-580VN X" / "rom.bin",
			b / ".." / "Resources" / "models" / "fx-580VN X" / "rom.bin",
		};
		for (const auto& c : candidates) {
			std::error_code ec;
			if (std::filesystem::is_regular_file(c, ec))
				return c.lexically_normal().string();
		}
	}
	return {};
}

// Examples are copied out of the app bundle on first use and then live in the
// user's application-support folder.  Rebuilding or reinstalling the app no
// longer overwrites edits made in the editor; the Reset Examples action is the
// only thing that restores the bundled copies.
std::string UserExamplesDir() {
	char* pref = SDL_GetPrefPath("Kin1009", "CasioEmuMsvc");
	if (!pref)
		return {};
	std::string root(pref);
	SDL_free(pref);
	return (std::filesystem::path(root) / "examples").string();
}

bool CopyExamplesTree(const std::string& source, const std::string& target,
					  bool overwrite) {
	if (source.empty() || target.empty())
		return false;
	std::error_code ec;
	std::filesystem::create_directories(target, ec);
	if (ec)
		return false;
	auto options = std::filesystem::copy_options::recursive;
	options |= overwrite ? std::filesystem::copy_options::overwrite_existing
						 : std::filesystem::copy_options::skip_existing;
	std::filesystem::copy(source, target, options, ec);
	return !ec;
}

std::string WizExamplesDir() {
	static std::string resolved;
	if (!resolved.empty())
		return resolved;
	const std::string bundled = BundledExamplesDir();
	const std::string user = UserExamplesDir();
	if (!user.empty()) {
		std::error_code ec;
		if (!std::filesystem::is_directory(user, ec))
			CopyExamplesTree(bundled, user, false);
		else
			CopyExamplesTree(bundled, user, false);
		if (std::filesystem::is_directory(user, ec)) {
			resolved = user;
			return resolved;
		}
	}
	resolved = bundled;
	return resolved;
}

void ResetExamplesToBundled() {
	const std::string bundled = BundledExamplesDir();
	const std::string user = UserExamplesDir();
	if (user.empty())
		return;
	std::error_code ec;
	std::filesystem::remove_all(user, ec);
	CopyExamplesTree(bundled, user, false);
}



// ---------------------------------------------------------------- small text
std::vector<std::string> SplitLines(const std::string& text) {
	std::vector<std::string> lines;
	std::string current;
	for (char c : text) {
		if (c == '\n') {
			lines.push_back(current);
			current.clear();
		} else if (c != '\r') {
			current.push_back(c);
		}
	}
	lines.push_back(current);
	return lines;
}

std::string JoinLines(const std::vector<std::string>& lines) {
	std::string out;
	for (size_t i = 0; i < lines.size(); ++i) {
		if (i)
			out.push_back('\n');
		out += lines[i];
	}
	return out;
}

// ---------------------------------------------------------------- targets
struct TargetChoice {
	const char* label;
	const char* name;   // wiz target name
	const char* lang;   // the language whose extension the sample uses
};
const TargetChoice kTargets[] = {
	{"880  fx-880BTG", "cwii", "cwiz"},
	{"580  fx-580VN X", "cw", "cwiz"},
	{"580 app (firmware patch)", "cwapp", "cwiz"},
	{"580 ROP (payload)", "cwrop", "cwiz"},
	{"880 ROP (payload)", "cwiirop", "cwiz"},
};

const char* kLanguages[] = {"Auto (by file name)", "Wiz (.wz)", "CWiz (.cwiz)", "RSC / RAC (.rsc)"};

// The RSC language definition now lives in WizEditorPanel.hpp so the dedicated
// RSC editor and this window highlight RSC identically.  Use the shared factory
// everywhere a document is loaded.
using casioemu::wizui::MakeRscLanguage;

const char* kSampleCwiz =
	"// CWiz - the C-syntax language of the Wiz toolchain. Build it here, then\n"
	"// press \"Build & Run\" to load the image into the model that is running.\n"
	"// See the Wiz repository, docs/GUIDE.md, for the language reference.\n"
	"\n"
	"int presses = 0;\n"
	"\n"
	"void main() {\n"
	"    clear();\n"
    "    print(4, 4, \"Hello from CWiz\");\n"
	"    while (1) {\n"
	"        if (key_hit(K_AC)) { presses = presses + 1; }\n"
	"        print(4, 20, \"AC  \", presses);\n"
	"        delay(2);\n"
	"    }\n"
	"}\n";

const char* kSampleWiz =
	"# Wiz - the original compact language of the toolchain.\n"
	"# Build this here, then press \"Build & Run\" to load it into the model.\n"
	"# See the Wiz repository, docs/GUIDE.md, for the language reference.\n"
	"\n"
	"x = 10\n"
	"\n"
	"def main():\n"
	"    clear()\n"
	"    print(4, 4, \"Hello from Wiz\")\n"
	"    print(4, 16, \"x =\", x)\n"
	"    while True:\n"
	"        delay(2)\n";

using casioemu::wizui::DiagColor;
inline const char* SevName(Sev sev) { return casioemu::wizui::DiagName(sev); }

// ---------------------------------------------------------------- the window
class ToolchainWindow : public UIWindow {
public:
	ToolchainWindow() : UIWindow("Wiz Compiler") {
		inital_size = ImVec2(960, 700);
		flags |= ImGuiWindowFlags_MenuBar;
		std::snprintf(file_name_, sizeof(file_name_), "%s", "program.cwiz");
		editor_.SetLanguageDefinition(TextEditor::LanguageDefinition::CPlusPlus());
		editor_.SetText(kSampleCwiz);
		MarkSaved();
		AddLog(Sev::Note, "Wiz toolchain " WIZ_VERSION " - see the Wiz repository for the language reference.");
	}

	bool OpenEditorDocument(const std::string& path, const std::string& text) override {
		const std::filesystem::path source(path);
		const std::string name = source.filename().string();
		std::snprintf(file_name_, sizeof(file_name_), "%s", name.c_str());
		working_dir_ = source.parent_path().string();
		editor_.SetText(text);
		editor_.SetErrorMarkers({});
		diags_.clear();
		log_.clear();
		if (wiz::is_cwapplink_path(path)) {
			target_idx_ = 2;
			lang_idx_ = 2;
			picked_target_ = true;
		} else if (source.extension() == ".rsc") {
			target_idx_ = 3;
			lang_idx_ = 3;
			picked_target_ = true;
		}
		ApplyLanguageForDocument();
		MarkSaved();
		return true;
	}

	void SetEditorTarget(const std::string& target) override {
		for (int index = 0; index < static_cast<int>(sizeof(kTargets) / sizeof(kTargets[0])); ++index) {
			if (target == kTargets[index].name) {
				target_idx_ = index;
				picked_target_ = true;
				return;
			}
		}
	}

	void SetEditorOriginalRom(const std::string& path) override {
		original_rom_override_ = path;
	}

	void SetEditorRopPadding(int padding) override {
		rop_pad_ = std::clamp(padding, 0, 4096);
	}

	bool CopyBuildLauncher() override {
		if (rop_launcher_hex_.empty())
			return false;
		ImGui::SetClipboardText(rop_launcher_hex_.c_str());
		AddLog(Sev::Note, "launcher copied to clipboard");
		return true;
	}

	void SetEditorLanguage(const std::string& language) override {
		if (language == "wiz")
			lang_idx_ = 1;
		else if (language == "cwiz")
			lang_idx_ = 2;
		else if (language == "rsc")
			lang_idx_ = 3;
		else
			lang_idx_ = 0;
	}

	void BuildEditorDocument(bool run) override {
		DoBuild(run);
	}

	void PreprocessEditorDocument() override {
		DoPreprocess();
	}

	void LintEditorDocument() override {
		RunLint();
	}

	void RenderCore() override {
		PickTargetFromModel();
		if (g_shellBuildRequest) {
			const bool run = g_shellBuildRunRequest;
			g_shellBuildRequest = false;
			g_shellBuildRunRequest = false;
			DoBuild(run);
		}
		// Remember the model's real ROM before any Build & Run can replace
		// ModelDefinition.rom_path with a generated session image.
		if (stock_rom_path_.empty() && m_emu)
			StockRomPath();
		if (!data_dir_set_) {
			wiz::set_data_dir(WizDataDir());
			data_dir_set_ = true;
		}
		RefreshEditorPalette();

		RenderMenuBar();
		RenderToolbar();
		ImGui::Separator();

		const float main_height = std::max(160.0f, ImGui::GetContentRegionAvail().y);

		if (ImGui::BeginTable("##wiz_layout", 2,
				ImGuiTableFlags_Resizable | ImGuiTableFlags_BordersInnerV |
					ImGuiTableFlags_SizingStretchProp,
				ImVec2(-1, main_height))) {
			ImGui::TableSetupColumn("Source", ImGuiTableColumnFlags_WidthStretch, 0.60f);
			ImGui::TableSetupColumn("Output", ImGuiTableColumnFlags_WidthStretch, 0.40f);
			ImGui::TableNextRow();

			ImGui::TableSetColumnIndex(0);
			RenderSourcePanel(main_height);

			ImGui::TableSetColumnIndex(1);
			RenderOutputPanel(main_height);

			ImGui::EndTable();
		}

		HandleShortcuts();
	}

private:
	// ------------------------------------------------------------ helpers
	const char* TargetName() const { return kTargets[target_idx_].name; }
	bool Is580() const {
		return m_emu && m_emu->ModelDefinition.model_name.find("580") != std::string::npos;
	}
	static const char* ModelLabel(const std::string& target) {
		if (target == "cwii")
			return "fx-880BTG";
		if (target == "cwapp")
			return "fx-580VN X app";
		return "fx-580VN X";
	}

	// The ROM that shipped with the model.  Build & Run / Patch replace
	// ModelDefinition.rom_path with a session image, so remember the stock one
	// before anything changes it.
	const std::string& StockRomPath() {
		if (!stock_rom_path_.empty() || !m_emu)
			return stock_rom_path_;
		std::string path = m_emu->ModelDefinition.rom_path;
		// A previous Build & Run may have left the model pointing at a session
		// image (``wiz/wiz-build.bin``, ``wiz/rom-patched-*.bin``).  Never treat
		// that generated file as the stock ROM: fall back to the model's ROM.
		if (path.rfind("wiz/", 0) == 0 || path.find("/wiz/") != std::string::npos) {
			if (m_emu->HasModelResource("rom.bin"))
				path = "rom.bin";
		}
		stock_rom_path_ = path;
		return stock_rom_path_;
	}

	// ROP entries are output kinds, not new hardware: they compile for the same
	// 580/880 chip but emit a gadget chain instead of a ROM image.
	bool IsRopTarget() const {
		const std::string name = TargetName();
		return name == "cwrop" || name == "cwiirop";
	}
	const char* HardwareTarget() const {
		const std::string name = TargetName();
		if (name == "cwrop")
			return "cw";
		if (name == "cwiirop")
			return "cwii";
		return TargetName();
	}

	const wiz::Target& Target() const { return wiz::get_target(HardwareTarget()); }

	std::string EffectiveLang() const {
		if (lang_idx_ == 1)
			return "wiz";
		if (lang_idx_ == 2)
			return "cwiz";
		if (lang_idx_ == 3)
			return "rsc";
		if (wiz::ends_with(file_name_, ".cwiz"))
			return "cwiz";
		if (wiz::ends_with(file_name_, ".wz"))
			return "wiz";
		if (wiz::ends_with(file_name_, ".rsc"))
			return "rsc";
		// No (or an unknown) extension: follow the target's language instead of
		// silently parsing a CWiz sample as Wiz.
		return kTargets[target_idx_].lang;
	}

	// ------------------------------------------------------- file / UI state
	casioemu::wizui::SourceKind CurrentKind() const {
		if (lang_idx_ == 1) return casioemu::wizui::SourceKind::Wiz;
		if (lang_idx_ == 3) return casioemu::wizui::SourceKind::Rsc;
		if (lang_idx_ == 2) return casioemu::wizui::SourceKind::Cwiz;
		return casioemu::wizui::KindForPath(file_name_);
	}

	const char* CurrentLanguageLabel() const {
		return casioemu::wizui::KindLabel(CurrentKind());
	}

	void ApplyLanguageForDocument() {
		editor_.SetLanguageDefinition(
			CurrentKind() == casioemu::wizui::SourceKind::Rsc
				? MakeRscLanguage()
				: TextEditor::LanguageDefinition::CPlusPlus());
	}

	// The editor clears IsTextChanged() on every Render(), so latch it there.
	void SyncDirty() {
		if (editor_.IsTextChanged())
			dirty_ = true;
	}

	void MarkSaved() {
		saved_text_ = editor_.GetText();
		dirty_ = false;
	}

	bool DocumentModified() const {
		return dirty_ || saved_text_ != editor_.GetText();
	}

	std::string StatusSummary() const {
		if (!rop_bytes_.empty())
			return wiz::fmt("chain %zu bytes @ %04X  |  launcher %zu @ %04X",
				rop_bytes_.size(), rop_base_, rop_launcher_.size(), rop_launcher_base_);
		if (built_ok_ && !last_build_.rom.empty())
			return wiz::fmt("image %zu bytes  |  %s", last_build_.rom.size(), TargetName());
		return std::string("no build result yet");
	}

	bool DiagPassesFilter(Sev severity) const {
		if (diag_filter_ == 1) return severity != Sev::Note;
		if (diag_filter_ == 2) return severity == Sev::Error;
		return true;
	}

	// A model picked from ModelCatalog is a UI hint: map it onto the nearest
	// ClassWiz build target, leaving every compiler call unchanged.
	void ApplyCatalogModel(size_t index) {
		const auto models = casioemu::wizui::CatalogModels();
		if (index >= models.size())
			return;
		const auto& model = models[index];
		const bool is_880 = model.hardware_target == "cwii" ||
			casioemu::wizui::Is880Name(model.name) ||
			model.hardware_id == casioemu::HW_CLASSWIZ_II;
		if (!is_880 && model.hardware_target != "cw" &&
			!casioemu::wizui::IsCwModelName(model.name)) {
			AddLog(Sev::Warning, "model " + model.name + " has no Wiz/CWiz target; keeping " +
				std::string(TargetName()));
			return;
		}
		target_idx_ = is_880 ? 0 : 1;
		picked_target_ = true;
		AddLog(Sev::Note, "model " + model.name + " -> target " + std::string(TargetName()));
	}

	// The model in the emulator decides which calculator we program for.
	// A source may carry its own #for sections.  Prefer the running model's
	// target when that section exists, otherwise use the only section present.
	void PickTargetFromSource(const std::string& source) {
		std::vector<std::string> sections;
		std::istringstream in(source);
		std::string line;
		while (std::getline(in, line)) {
			const size_t first = line.find_first_not_of(" \t");
			if (first == std::string::npos || line[first] != '#')
				continue;
			std::istringstream rest(line.substr(first + 1));
			std::string directive;
			rest >> directive;
			if (directive != "for")
				continue;
			std::string remaining;
			std::getline(rest, remaining);
			// Split by comma and whitespace, like targets.cpp parse_header_names
			std::string cur;
			for (char c : remaining) {
				if (c == ',' || c == ' ' || c == '\t' || c == '#') {
					if (!cur.empty()) {
						if (std::find(sections.begin(), sections.end(), cur) == sections.end())
							sections.push_back(cur);
						cur.clear();
					}
					if (c == '#')
						break;
				} else {
					cur.push_back(c);
				}
			}
			if (!cur.empty() && std::find(sections.begin(), sections.end(), cur) == sections.end())
				sections.push_back(cur);
		}
		if (sections.empty())
			return;
		auto index_for = [](const std::string& value) -> int {
			if (value == "880" || value == "cwii") return 0;
			if (value == "580" || value == "cw") return 1;
			if (value == "cwapp") return 2;
			if (value == "cwrop" || value == "580rop") return 3;
			if (value == "cwiirop" || value == "880rop") return 4;
			return -1;
		};
		const int model_index = (m_emu && m_emu->hardware_id == casioemu::HW_CLASSWIZ_II) ? 0 : 1;
		int chosen = -1;
		for (const auto& section : sections) {
			if (index_for(section) == model_index) {
				chosen = model_index;
				break;
			}
		}
		if (chosen < 0 && sections.size() == 1)
			chosen = index_for(sections.front());
		if (chosen >= 0 && chosen != target_idx_) {
			target_idx_ = chosen;
			AddLog(Sev::Note, wiz::fmt("source selects target %s", kTargets[target_idx_].name));
		}
	}

	void PickTargetFromModel() {
		if (picked_target_ || !m_emu)
			return;
		picked_target_ = true;
		// CY-23D is HW_CLASSWIZ (4) with u16 false but is a 580-compatible ROM
		// (256K, same RAM map as 580). Treat all HW_CLASSWIZ as 580 (cw)
		// and HW_CLASSWIZ_II as 880 (cwii), regardless of u16 flag.
		if (m_emu->ModelDefinition.hardware_id == casioemu::HW_CLASSWIZ)
			target_idx_ = 1;      // fx-580VN X, CY-23D, 991CN X, etc. (580/cw)
		else if (m_emu->ModelDefinition.hardware_id == casioemu::HW_CLASSWIZ_II)
			target_idx_ = 0;      // fx-880BTG, 991CW, etc. (880/cwii)
	}

	void AddLog(Sev sev, const std::string& text) {
		log_.push_back({sev, text});
		if (sev == Sev::Error)
			casioemu::shell::AppendDiagnostic(casioemu::shell::LogSeverity::Error, text);
		else if (sev == Sev::Warning)
			casioemu::shell::AppendDiagnostic(casioemu::shell::LogSeverity::Warning, text);
		else
			casioemu::shell::AppendOutput(text);
	}

	// Compile once; a failure comes back as a single diagnostic.
	bool Compile(const std::string& src, wiz::BuildResult& out, Diag& diag,
				 const std::string& forced_target = std::string()) {
		const std::string target = forced_target.empty() ? HardwareTarget() : forced_target;
		try {
			const std::string source_path = SourcePath();
			if (EffectiveLang() == "cwiz")
				out = wiz::build_cwiz(src, target, source_path);
			else
				out = wiz::build_source(src, target, source_path);
			return true;
		} catch (const wiz::CompileError& e) {
			diag = {Sev::Error, e.line, e.col, e.what()};
			std::string message = e.what();
			if (message.find("section") != std::string::npos && message.find("for") != std::string::npos) {
				diag.msg += "  (selected target " + target +
					"; choose the Target that matches the source's #for section, or add #for " + target + ")";
			}
			return false;
		} catch (const std::exception& e) {
			diag = {Sev::Error, -1, -1, e.what()};
			std::string message = e.what();
			if (message.find("cannot read") != std::string::npos ||
				message.find("runtime.asm") != std::string::npos)
				diag.msg = message + "  (looked in " + wiz::data_dir() + ")";
			return false;
		}
	}

	void DoBuild(bool run_after) {
		log_.clear();
		diags_.clear();
		built_ok_ = false;
		editor_.SetErrorMarkers({});
		// Problems must reflect this build, not the previous one. Live lint
		// diagnostics for the open file are kept by the shell.
		casioemu::shell::ClearBuildDiagnostics();
		casioemu::wizui::ResetBuildSummary();
		wiz::set_data_dir(WizDataDir());
		if (wiz::is_cwapplink_path(SourcePath())) {
			DoBuildLink(run_after);
			return;
		}

		const std::string src = editor_.GetText();
		PickTargetFromModel();
		PickTargetFromSource(src);
		// `#patch <target>` is a full-ROM build: the source is compiled at origin
		// 0 for the patch target and relocated into a discovered ROM cave.  The
		// IDE uses the same shared build API as `wizc` so diagnostics and the
		// artifact are identical to a command-line build.
		std::string patch_target;
		try {
			if (EffectiveLang() == "cwiz")
				patch_target = wiz::cwiz_patch_target(src, SourcePath());
		} catch (const wiz::CompileError& e) {
			AddLog(Sev::Error, wiz::fmt("%s:%d:%d: %s", SourcePath().c_str(), e.line, e.col,
											e.what()));
			casioemu::shell::NotifyBuildFinished(false);
			return;
		}
		if (!patch_target.empty()) {
			if (!m_emu) {
				AddLog(Sev::Error, "no running model for #patch (open a calculator first)");
				casioemu::shell::NotifyBuildFinished(false);
				return;
			}
			std::vector<uint8_t> base;
			try {
				base = m_emu->ReadModelResource(StockRomPath());
			} catch (const std::exception& e) {
				AddLog(Sev::Error, std::string("cannot read the stock ROM for #patch: ") + e.what());
				casioemu::shell::NotifyBuildFinished(false);
				return;
			}
			std::string descriptor;
			std::vector<std::string> notes, warnings;
			try {
				last_build_ = wiz::build_patched_cwiz(src, SourcePath(), base,
													  descriptor, notes, warnings);
			} catch (const wiz::CompileError& e) {
				AddLog(Sev::Error, wiz::fmt("%s:%d:%d: %s", SourcePath().c_str(), e.line, e.col,
												e.what()));
				casioemu::shell::NotifyBuildFinished(false);
				return;
			} catch (const std::exception& e) {
				AddLog(Sev::Error, e.what());
				casioemu::shell::NotifyBuildFinished(false);
				return;
			}
			for (const std::string& warning : warnings) AddLog(Sev::Warning, warning);
			for (const std::string& note : notes) AddLog(Sev::Note, note);
			AddLog(Sev::Note, wiz::fmt("#patch %s: full %zu-byte ROM", patch_target.c_str(),
									  last_build_.rom.size()));
			const std::string desc_path = SourcePath().substr(0, SourcePath().rfind('.')) + ".patch.json";
			if (!wiz::write_text_file(desc_path, descriptor))
				AddLog(Sev::Warning, "cannot write patch descriptor: " + desc_path);
			else
				AddLog(Sev::Note, "patch descriptor: " + desc_path);
			last_build_source_ = src;
			built_ok_ = true;
			rop_launcher_hex_.clear();
			const size_t size = last_build_.rom.size();
			WriteArtifacts();
			PublishBuildSummary(casioemu::wizui::BuildMode::Patched, size,
								wiz::fmt("#patch %s", patch_target.c_str()));
			casioemu::shell::NotifyBuildFinished(true);
			if (run_after)
				LoadIntoEmulator();   // #patch produces a complete ROM image
			return;
		}
		// A ROP target (or a `#rop` source) is a gadget-chain payload, not a ROM
		// image: compile it with the ROP backend and hand the bytes to the
		// debugger.
		if (EffectiveLang() == "rsc" || IsRopTarget() || wiz::source_is_rop(src)) {
			DoRopBuild(src, run_after);
			return;
		}
		// `wizc` auto-detects a #cwapp section.  The debugger must do the same,
		// otherwise selecting "580 fx-580VN X" builds a plain 1 KB program and
		// then tries to load it over the firmware. CY-23D is 580-compatible
		// but its ROM hooks differ from 580VN X, so keep it plain for Build & Run.
		if (TargetName() == std::string("cw") && EffectiveLang() == "cwiz" && SourceHasCwapp(src) &&
			!(m_emu && m_emu->ModelDefinition.model_name == "CY-23D")) {
			target_idx_ = 2;
			AddLog(Sev::Note, "source has #cwapp; switching to the firmware app target");
		}
		const std::string target = TargetName();

		AddLog(Sev::Note, wiz::fmt("building for %s (%s)", target.c_str(), ModelLabel(target)));
		Diag diag;
		wiz::BuildResult result;
		if (!Compile(src, result, diag)) {
			diags_.push_back(diag);
			if (diag.line > 0)
				editor_.SetErrorMarkers({ {diag.line, diag.msg} });
			AddLog(Sev::Error, wiz::fmt("%s: %s", SevName(diag.sev), diag.msg.c_str()));
			casioemu::shell::NotifyBuildFinished(false);
			return;
		}

		rop_launcher_hex_.clear();
		last_build_ = std::move(result);
		last_build_source_ = src;
		built_ok_ = true;
		for (const std::string& note : wiz::last_notes())
			AddLog(Sev::Note, note);
		ReportStats();
		PublishBuildSummary(last_build_.cwapp ? casioemu::wizui::BuildMode::Cwapp :
			casioemu::wizui::BuildMode::Rom, last_build_.rom.size());
		casioemu::shell::NotifyBuildFinished(true);
		if (run_after) {
			if (target == "cwapp" && Is580())
				PatchCurrentROM();
			else
				LoadIntoEmulator();
		}
	}

	bool ApplySessionRom(const std::string& name, const std::vector<uint8_t>& rom,
						 std::string& error) {
		try {
			m_emu->WriteModelSessionResource(name, rom);
		} catch (const std::exception& e) {
			error = std::string("cannot write the session image: ") + e.what();
			return false;
		}
		const bool was_paused = m_emu->GetPaused();
		m_emu->SetPaused(true);
		bool loaded = false;
		{
			std::lock_guard<casioemu::FairRecursiveMutex> lock(m_emu->access_mx);
			const std::string previous = m_emu->ModelDefinition.rom_path;
			m_emu->ModelDefinition.rom_path = name;
			loaded = m_emu->chipset.ReloadRom(error);
			if (!loaded)
				m_emu->ModelDefinition.rom_path = previous;
		}
		m_emu->SetPaused(was_paused);
		// Boot the freshly loaded image from its reset vector instead of leaving
		// the CPU in whatever state the previous program was in.
		if (loaded)
			m_emu->ResetToMainMenu();
		return loaded;
	}

	// A .cwapplink project: compile every listed app, place each one in its own
	// block, append the extra apps as modes, and load the single resulting ROM.
	void DoBuildLink(bool run_after) {
		log_.clear();
		diags_.clear();
		built_ok_ = false;
		editor_.SetErrorMarkers({});
		casioemu::shell::ClearBuildDiagnostics();
		casioemu::wizui::ResetBuildSummary();
		if (!m_emu) {
			AddLog(Sev::Error, "no running model");
			casioemu::shell::NotifyBuildFinished(false);
			return;
		}
		if (!Is580()) {
			AddLog(Sev::Error,
				   "cwapplink projects build fx-580VN X app code; the fx-880BTG has no cwapp "
				   "boot/runtime target");
			casioemu::shell::NotifyBuildFinished(false);
			return;
		}
		const std::string project = SourcePath();
		std::vector<uint8_t> stock;
		try {
			const std::string bundled = BundledStock580Path();
			if (!bundled.empty()) {
				std::ifstream stream(bundled, std::ios::binary);
				if (!stream)
					throw std::runtime_error("cannot open bundled stock ROM: " + bundled);
				stock.assign(std::istreambuf_iterator<char>{stream},
							 std::istreambuf_iterator<char>{});
			} else {
				stock = m_emu->ReadModelResource(StockRomPath());
			}
		} catch (const std::exception& e) {
			AddLog(Sev::Error, std::string("cannot read the stock ROM: ") + e.what());
			casioemu::shell::NotifyBuildFinished(false);
			return;
		}
		wiz::CwappLinkResult result = wiz::build_cwapplink(project, stock, false);
		for (const std::string& warning : result.warnings) AddLog(Sev::Warning, warning);
		if (!result.ok) {
			AddLog(Sev::Error,
				   wiz::fmt("%s%s: %s", result.error_file.empty() ? project.c_str() : result.error_file.c_str(),
							result.error_line > 0 ? wiz::fmt(":%d", result.error_line).c_str() : "",
							result.error.c_str()));
			casioemu::shell::NotifyBuildFinished(false);
			return;
		}

		bin_path_ = std::filesystem::path(project).replace_extension(".bin").string();
		asm_path_.clear();
		WriteFile(bin_path_, std::string(result.rom.begin(), result.rom.end()));
		AddLog(Sev::Note, wiz::fmt("cwapplink: %zu app(s), %zu bytes ROM", result.apps.size(),
								   result.rom.size()));
		for (const wiz::CwappLinkApp& app : result.apps) {
			AddLog(Sev::Note,
				   wiz::fmt("  slot %d  key %-3s  entry %05X  %5u bytes  %s", app.slot,
							app.key.empty() ? "-" : app.key.c_str(), app.entry, app.size,
							std::filesystem::path(app.path).filename().string().c_str()));
		}
		built_ok_ = true;
		PublishBuildSummary(casioemu::wizui::BuildMode::Cwapp, result.rom.size(),
							wiz::fmt("%zu apps", result.apps.size()));
		casioemu::shell::NotifyBuildFinished(true);
		if (run_after) {
			std::string error;
			if (!ApplySessionRom("wiz/rom-cwapplink.bin", result.rom, error)) {
				AddLog(Sev::Error, "the emulator refused the multi-app ROM: " + error);
				return;
			}
			AddLog(Sev::Note, "loaded the multi-app ROM into the running model");
		}
	}

	void DoRopBuild(const std::string& src, bool run_after) {
		log_.clear();
		diags_.clear();
		built_ok_ = false;
		editor_.SetErrorMarkers({});
		casioemu::shell::ClearBuildDiagnostics();
		casioemu::wizui::ResetBuildSummary();

		const std::string model = std::string(HardwareTarget()) == "cwii" ? "880" : "580";
		AddLog(Sev::Note, wiz::fmt("building for rop (%s)", ModelLabel(model == "880" ? "cwii" : "cw")));

		// The UI padding slider overrides any #pad/#nopad line in the source.
		// Inject it before the first section header and drop the source's own
		// directives, so section selection cannot hide it.
		const bool direct_rsc = EffectiveLang() == "rsc";
		std::string effective;
		if (!direct_rsc)
			effective = "#pad " + std::to_string(std::max(0, rop_pad_)) + "\n";
		{
			std::istringstream in(src);
			std::string line;
			while (std::getline(in, line)) {
				if (direct_rsc) {
					effective += line;
					effective.push_back('\n');
					continue;
				}
				const size_t first = line.find_first_not_of(" \t");
				if (first != std::string::npos && line[first] == '#') {
					std::string directive = line.substr(first + 1);
					const size_t end = directive.find_first_of(" \t");
					if (end != std::string::npos)
						directive.resize(end);
					if (directive == "pad" || directive == "nopad")
						continue;
				}
				effective += line;
				effective.push_back('\n');
			}
		}
		// RAC is required for ROP now.  It is a separate GPL-3.0 tool: the app
		// runs rac.py as a process, it never links its code.
		std::string directory;
		if (m_emu)
			directory = m_emu->GetModelFilePath("wiz");
		if (directory.empty())
			directory = "wiz";
		std::error_code ec;
		std::filesystem::create_directories(directory, ec);
		bin_path_ = (std::filesystem::path(directory) / (Stem() + ".bin")).string();
		rsc_path_ = std::filesystem::path(bin_path_).replace_extension(".rsc").string();

		auto hex_bytes = [](const std::vector<uint8_t>& bytes) {
			std::string out;
			for (size_t i = 0; i < bytes.size(); ++i)
				out += wiz::fmt(i ? " %02X" : "%02X", bytes[i]);
			return out;
		};

		std::string rac_path = wiz::default_rac_path();
		// A development build often sits in CasioEmuMsvc-Mod/build-* while the
		// RAC checkout is in the repository root.  The model's session image
		// lives at <model>/wiz, so <model>/../../tools is the repo root.
		if (!wiz::rac_available(rac_path) && m_emu) {
			std::error_code rec;
			const std::filesystem::path session = m_emu->GetModelFilePath("wiz");
			const std::filesystem::path candidate =
				session.parent_path().parent_path().parent_path() / "tools" /
				"rac-compiler" / "rac.py";
			if (std::filesystem::is_regular_file(candidate, rec))
				rac_path = candidate.string();
		}
		if (!wiz::rac_available(rac_path)) {
			const std::string message =
				"RAC-Compiler is required for ROP builds (not found at " + rac_path +
				"). Run tools/fetch_rac.sh in the Wiz checkout, or set RAC_COMPILER "
				"to its rac.py.";
			AddLog(Sev::Error, message);
			diags_.push_back({Sev::Error, -1, -1, message});
			casioemu::shell::NotifyBuildFinished(false);
			return;
		}
		wiz::RacRopResult rac;
		try {
			rac = wiz::build_rop_rac(effective, model, EffectiveLang(), rsc_path_, rac_path);
		} catch (const std::exception& e) {
			AddLog(Sev::Error, e.what());
			diags_.push_back({Sev::Error, -1, -1, e.what()});
			casioemu::shell::NotifyBuildFinished(false);
			return;
		}
		if (!rac.ok) {
			AddLog(Sev::Error, rac.error);
			diags_.push_back({Sev::Error, -1, -1, rac.error});
			casioemu::shell::NotifyBuildFinished(false);
			return;
		}
		std::vector<uint8_t> payload = rac.payload;
		std::vector<uint8_t> launcher = rac.launcher;
		const uint32_t payload_base = rac.payload_base;
		const uint32_t launcher_base = rac.launcher_base;
		AddLog(Sev::Note, wiz::fmt("RAC backend: %s -> %s", rac.rac_path.c_str(),
								   rac.rsc_path.c_str()));
		AddLog(Sev::Note, wiz::fmt("launcher: RAC @section.launcher (%zu bytes @ %04X)",
								   launcher.size(), launcher_base));
		if (payload.empty()) {
			AddLog(Sev::Error, "the payload is empty");
			casioemu::shell::NotifyBuildFinished(false);
			return;
		}

		built_ok_ = true;
		rop_bytes_ = std::move(payload);
		rop_base_ = payload_base;
		rop_launcher_ = std::move(launcher);
		rop_launcher_base_ = launcher_base;
		rop_launcher_hex_ = hex_bytes(rop_launcher_);
		AddLog(Sev::Note, wiz::fmt("00 padding: %d byte(s)", std::max(0, rop_pad_)));
		AddLog(Sev::Note, wiz::fmt("payload %zu bytes @ %04X, launcher %zu bytes @ %04X",
								   rop_bytes_.size(), rop_base_, rop_launcher_.size(),
								   rop_launcher_base_));
		AddLog(Sev::Note, "launcher: " + rop_launcher_hex_);

		WriteFile(bin_path_, std::string(rop_bytes_.begin(), rop_bytes_.end()));
		AddLog(Sev::Note, wiz::fmt("wrote %s", bin_path_.c_str()));
		AddLog(Sev::Note, wiz::fmt("wrote %s", rsc_path_.c_str()));

		// Also write the assembly listing next to the .bin, like wizc does.
		// The compiler writes it in the community ROP source style (`lbl`,
		// gadget mnemonics, `hex`, `adr(label)`), which is what the community
		// examples use.
		asm_path_ = (std::filesystem::path(directory) / (Stem() + ".asm")).string();
		std::string listing = wiz::fmt("# ROP payload @ %04X (%zu bytes)\n# launcher @ %04X (%zu bytes)\n",
									   rop_base_, rop_bytes_.size(), rop_launcher_base_, rop_launcher_.size());
		listing += "# launcher: " + rop_launcher_hex_ + "\n";
		listing += "# built by RAC from " + rsc_path_ + "\n";
		if (!rac.log.empty())
			listing += "\n# ---- RAC ----\n" + rac.log;
		last_asm_listing_ = listing;
		WriteFile(asm_path_, listing);
		PublishBuildSummary(casioemu::wizui::BuildMode::Rop, rop_bytes_.size(),
			wiz::fmt("payload @ %04X, launcher @ %04X", rop_base_, rop_launcher_base_));
		AddLog(Sev::Note, wiz::fmt("wrote %s", asm_path_.c_str()));

		if (run_after)
			InjectRop();
	}

	void InjectRop() {
		if (!m_emu || !me_mmu || rop_bytes_.empty()) {
			AddLog(Sev::Error, "the debugger is not attached");
			return;
		}
		// Injecting while the calculator is running races the firmware's own
		// writes, so pause, write, then resume.
		const bool was_paused = m_emu->GetPaused();
		m_emu->SetPaused(true);
		// Clear the injection area first (flappy-bird / repeated-run fix)
		for (uint32_t z = rop_base_; z < rop_base_ + 256; ++z) me_mmu->WriteData(z, 0, 0);
		for (uint32_t z = rop_launcher_base_; z < rop_launcher_base_ + 32; ++z) me_mmu->WriteData(z, 0, 0);

		auto write_block = [this](uint32_t base, const std::vector<uint8_t>& bytes, const char* what) {
			for (size_t i = 0; i < bytes.size(); ++i)
				me_mmu->WriteData(base + static_cast<uint32_t>(i), bytes[i], 0);
			for (size_t i = 0; i < bytes.size(); ++i) {
				if (me_mmu->ReadData(base + static_cast<uint32_t>(i), false) != bytes[i]) {
					AddLog(Sev::Error, wiz::fmt("%s write failed @ %04X+%zu (not RAM)", what, base, i));
					if (std::strcmp(what, "launcher") == 0)
						AddLog(Sev::Error, "use #launcher common (580 D180, 880 9268)");
					return false;
				}
			}
			AddLog(Sev::Note, wiz::fmt("%s verified @ %04X (%zu bytes)", what, base, bytes.size()));
			return true;
		};
		if (!write_block(rop_base_, rop_bytes_, "payload")) {
			m_emu->SetPaused(was_paused);
			return;
		}
		if (!write_block(rop_launcher_base_, rop_launcher_, "launcher")) {
			m_emu->SetPaused(was_paused);
			return;
		}

		// A launcher in the program input area is firmware data, not CPU code:
		// the calculator starts it through its program/expression interpreter
		// with EXE.  Setting PC there would execute the ROM at the same address
		// instead (verified in the headless build), so only launchers placed in
		// free RAM get a direct PC transfer.
		const bool input_area = rop_launcher_base_ == 0xD180 || rop_launcher_base_ == 0x9268;
		if (input_area) {
			AddLog(Sev::Note, wiz::fmt("launcher staged in the program input area @ %04X",
									   rop_launcher_base_));
			AddLog(Sev::Note, "start it with EXE (=); the calculator interprets the "
							  "launcher bytes with its program interpreter");
		} else if (auto* cpu = m_emu->chipset.epscpu) {
			cpu->SetPC(rop_launcher_base_ / 2);   // SetPC takes a word address
			AddLog(Sev::Note, wiz::fmt("PC -> launcher @ %04X; running", rop_launcher_base_));
		}
		m_emu->SetPaused(was_paused);
	}

	// The linter is the same engine as the `wizlint` command-line tool: the
	// compiler's own diagnostics plus the curated style/robustness rules.
	void RunLint() {
		diags_.clear();
		editor_.SetErrorMarkers({});
		wiz::set_data_dir(WizDataDir());

		const std::vector<wiz::LintDiagnostic> results =
			wiz::lint_source(editor_.GetText(), file_name_, HardwareTarget());

		TextEditor::ErrorMarkers markers;
		int errors = 0, warnings = 0, notes = 0;
		for (const wiz::LintDiagnostic& item : results) {
			Sev sev = Sev::Note;
			if (item.severity == wiz::LintSeverity::Error) {
				sev = Sev::Error;
				++errors;
			} else if (item.severity == wiz::LintSeverity::Warning) {
				sev = Sev::Warning;
				++warnings;
			} else {
				++notes;
			}
			const std::string message =
				item.rule.empty() ? item.message : item.message + "  [" + item.rule + "]";
			diags_.push_back({sev, item.line, item.col, message});
			if (item.line > 0)
				markers[item.line] = item.message;
		}
		editor_.SetErrorMarkers(markers);
		AddLog(errors ? Sev::Error : (warnings ? Sev::Warning : Sev::Note),
			   wiz::fmt("lint: %d error(s), %d warning(s), %d note(s)", errors, warnings, notes));
	}

	void PublishBuildSummary(casioemu::wizui::BuildMode mode, size_t size,
			const std::string& info = std::string()) {
		auto& summary = const_cast<casioemu::wizui::BuildSummary&>(casioemu::wizui::GetBuildSummary());
		summary.mode = mode;
		summary.ready = true;
		summary.target = kTargets[target_idx_].label;
		summary.source = file_name_;
		summary.binPath = bin_path_;
		summary.asmPath = asm_path_;
		summary.launcherHex = rop_launcher_hex_;
		summary.listing = last_asm_listing_;
		summary.error.clear();
		summary.info = info;
		summary.size = size;
	}

	void ReportStats() {
		const wiz::Target& tg = Target();
		int ram_high = 0;
		for (const auto& item : last_build_.variables)
			ram_high = std::max(ram_high, item.second);
		const int ram_used = ram_high ? ram_high + 2 - tg.var_base : 0;
		const int ram_total = tg.var_limit - tg.var_base;
		WriteArtifacts();
		AddLog(Sev::Note, wiz::fmt("ROM %zu / %d bytes   RAM %d / %d bytes   %zu variable(s)",
								   last_build_.rom.size(), tg.rom_limit, ram_used, ram_total,
								   last_build_.variables.size()));
		AddLog(Sev::Note, wiz::fmt("wrote %s & %s", bin_path_.c_str(), asm_path_.c_str()));
	}

	// Write source, listing and image next to the model, so an outer toolchain
	// (patch_menu, wizrun, a real calculator) can pick them up.
	void WriteArtifacts() {
		std::string directory;
		if (m_emu)
			directory = m_emu->GetModelFilePath("wiz");
		if (directory.empty())
			directory = "wiz";
		std::error_code ec;
		std::filesystem::create_directories(directory, ec);

		const std::string stem = Stem();
		bin_path_ = (std::filesystem::path(directory) / (stem + ".bin")).string();
		asm_path_ = (std::filesystem::path(directory) / (stem + ".asm")).string();
		src_path_ = (std::filesystem::path(directory) / std::string(file_name_)).string();

		WriteFile(bin_path_, std::string(last_build_.rom.begin(), last_build_.rom.end()));
		WriteFile(asm_path_, last_build_.full_asm);
		WriteFile(src_path_, editor_.GetText());
	}

	static void WriteFile(const std::string& path, const std::string& data) {
		std::ofstream stream(path, std::ios::binary);
		if (stream && !data.empty())
			stream.write(data.data(), static_cast<std::streamsize>(data.size()));
	}

	// Bring the separate "Add Modes" panel to the front.  The panel is
	// registered next to this window and uses the cwmode library.
	void OpenAddModesWindow() {
		for (UIWindow* window : windows) {
			if (window && window->name && std::strcmp(window->name, "Add Modes") == 0) {
				window->BringToFront();
				return;
			}
		}
	}

	// Patch the stock ROM in memory, write the result as a session image and
	// reboot the model on it.  The stock file is never modified: the emulator
	// runs a duplicate, and "Stock ROM" switches back.
	void PatchCurrentROM(bool in_place = false, const std::string& base_file = std::string()) {
		if (!m_emu)
			return;
		if (!Is580()) {
			AddLog(Sev::Error, "the menu patch is only wired for the fx-580VN X (this model is not a 580)");
			return;
		}
		const std::string src = editor_.GetText();
		if (EffectiveLang() != "cwiz" || !SourceHasCwapp(src)) {
			AddLog(Sev::Error, "Patch ROM is for a CWiz #cwapp source; this source has no #cwapp section");
			AddLog(Sev::Note, "a plain program uses Build & Run instead");
			return;
		}

		// Build with the app target and patch the *compiled image*, not a
		// re-parse of the editor.  This keeps the language and target identical
		// to the successful build and avoids odd parser errors from a mismatch.
		wiz::BuildResult image;
		Diag diag;
		if (!Compile(src, image, diag, "cwapp")) {
			diags_.push_back(diag);
			if (diag.line > 0)
				editor_.SetErrorMarkers({ {diag.line, diag.msg} });
			AddLog(Sev::Error, wiz::fmt("%s: %s", SevName(diag.sev), diag.msg.c_str()));
			return;
		}

		const std::string stock = StockRomPath();
		const std::string base = base_file.empty() ? stock : base_file;
		std::vector<uint8_t> rom;
		try {
			if (base_file.empty()) {
				rom = m_emu->ReadModelResource(base);
			} else {
				std::ifstream in(base_file, std::ios::binary);
				rom.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
			}
		} catch (const std::exception& e) {
			AddLog(Sev::Error, std::string("cannot read the ROM: ") + e.what());
			return;
		}
		if (rom.size() != 262144) {
			AddLog(Sev::Error, wiz::fmt("the ROM (%s) is %zu bytes, not a 256 KB fx-580VN X dump",
									  base.c_str(), rom.size()));
			return;
		}

		// Extra app form: `#cwapp <slot> <text> <icon> <selected>` appends a
		// new mode (and its own code block) instead of replacing a menu slot.
		if (image.cwapp_extra) {
			wiz::CwappLinkResult lr =
				wiz::build_cwapp_single_image(image, SourcePath(), rom, false);
			for (const std::string& warning : lr.warnings) AddLog(Sev::Warning, warning);
			if (!lr.ok) {
				AddLog(Sev::Error, wiz::fmt("extra app: %s", lr.error.c_str()));
				return;
			}
			const wiz::CwappLinkApp app = lr.apps.empty() ? wiz::CwappLinkApp{} : lr.apps.front();
			const std::string name = wiz::fmt("wiz/rom-extra-%d.bin", app.slot);
			std::string error;
			if (!ApplySessionRom(name, lr.rom, error)) {
				AddLog(Sev::Error, "the emulator refused the extra-app ROM: " + error);
				return;
			}
			AddLog(Sev::Note,
				   wiz::fmt("extra app slot %d key %s added; stock ROM on disk is unchanged",
							app.slot, app.key.empty() ? "-" : app.key.c_str()));
			PublishBuildSummary(casioemu::wizui::BuildMode::Cwapp, lr.rom.size(),
								wiz::fmt("slot %d", app.slot));
			return;
		}

		// A #slot n directive in the source chooses the menu slot; otherwise the
		// selector next to the button does.
		int patch_slot = slot_ + 1;
		if (const int from_source = SourceMenuSlot(src)) {
			patch_slot = from_source;
			slot_ = from_source - 1;
			AddLog(Sev::Note, wiz::fmt("using #slot %d from the source", patch_slot));
		}

		// The bundled dump is a different firmware revision from the one the
		// hook addresses were read from; allow the mismatch and report it.
		wiz::RomPatchReport report = wiz::patch_rom_image(std::move(rom), image, patch_slot,
													 /*force=*/true,
													 /*allow_hook_mismatch=*/true);
		for (const std::string& warning : report.warnings)
			AddLog(Sev::Warning, warning);
		if (!report.ok) {
			AddLog(Sev::Error, wiz::fmt("patch: %s%s", report.error.c_str(),
										report.error_line > 0
											? wiz::fmt(" (line %d)", report.error_line).c_str()
											: ""));
			return;
		}

		std::string name;
		if (in_place)
			name = stock;
		else if (base_file.empty())
			name = wiz::fmt("wiz/rom-patched-%c.bin", "123456789ABC"[patch_slot - 1]);
		else {
			std::string stem = std::filesystem::path(base_file).stem().string();
			if (stem.empty())
				stem = "custom";
			name = "wiz/rom-" + stem + ".bin";
		}
		try {
			// Keep the untouched base once, so "Stock ROM" can always recover.
			if (in_place && !m_emu->HasModelResource(stock + ".orig"))
				m_emu->WriteModelSessionResource(stock + ".orig", rom);
			m_emu->WriteModelSessionResource(name, report.rom);
		} catch (const std::exception& e) {
			AddLog(Sev::Error, std::string("cannot write the patched image: ") + e.what());
			return;
		}

		const bool was_paused = m_emu->GetPaused();
		m_emu->SetPaused(true);
		std::string error;
		bool loaded = false;
		{
			std::lock_guard<casioemu::FairRecursiveMutex> lock(m_emu->access_mx);
			const std::string previous = m_emu->ModelDefinition.rom_path;
			m_emu->ModelDefinition.rom_path = name;
			loaded = m_emu->chipset.ReloadRom(error);
			if (!loaded)
				m_emu->ModelDefinition.rom_path = previous;
		}
		m_emu->SetPaused(was_paused);
		if (!loaded) {
			AddLog(Sev::Error, "the emulator refused the patched image: " + error);
			return;
		}

		stock_rom_ = stock;
		PublishBuildSummary(casioemu::wizui::BuildMode::Cwapp, report.rom.size(),
			wiz::fmt("slot %c patched image in session (%s)", "123456789ABC"[patch_slot - 1], name.c_str()));
		AddLog(Sev::Note, wiz::fmt("patched slot %c (%d bytes) & rebooted%s",
								  "123456789ABC"[patch_slot - 1], report.code_size,
								  in_place ? " (original ROM overwritten, backup at .orig)"
										   : (base_file.empty() ? "" : " (custom ROM copy)")));
	}

	// The directory of the opened document/example.  Build and file open share
	// this state, so relative #include, #binary and icon paths resolve against
	// the document, not the process working directory.
	std::string SourcePath() const {
		if (working_dir_.empty()) return file_name_;
		const std::filesystem::path name(file_name_);
		if (name.is_absolute()) return name.string();
		return (std::filesystem::path(working_dir_) / name).string();
	}

	std::string Stem() const {
		std::string s = file_name_;
		const size_t dot = s.rfind('.');
		if (dot != std::string::npos)
			s.resize(dot);
		return s.empty() ? std::string("program") : s;
	}

	// ------------------------------------------------------------ emulator
	void LoadIntoEmulator() {
		if (!m_emu)
			return;
		if (std::string(TargetName()) == "cwapp") {
			AddLog(Sev::Note, "this target is a firmware patch: patch it into the ROM with patch_menu "
							  "and run the patched firmware");
			return;
		}
		const std::string stock = original_rom_override_.empty() ? StockRomPath() : original_rom_override_;
		if (stock.empty()) {
			AddLog(Sev::Error, "this model has no ROM file to replace");
			return;
		}

		size_t stock_size = 0;
		try {
			if (original_rom_override_.empty())
				stock_size = m_emu->ReadModelResource(stock).size();
			else {
				std::ifstream in(stock, std::ios::binary | std::ios::ate);
				if (in)
					stock_size = static_cast<size_t>(in.tellg());
			}
		} catch (const std::exception&) {
		}
		if (stock_size && last_build_.rom.size() > stock_size) {
			AddLog(Sev::Error, wiz::fmt("the image is %zu bytes but the model ROM is only %zu",
										last_build_.rom.size(), stock_size));
			return;
		}
		// A plain Wiz program is a short image (about 1 KB) that starts at
		// address 0.  The emulator expects a full ROM buffer and copies the
		// image over the previous one; pad it with erased flash (0xFF) instead
		// of leaving the stock firmware behind it.
		std::vector<uint8_t> image = last_build_.rom;
		if (stock_size && image.size() < stock_size) {
			image.resize(stock_size, 0xFF);
		}

		// Keep the image beside the model and point the model's rom_path at it, so
		// the stock ROM stays untouched on disk.
		std::string directory = m_emu->GetModelFilePath("wiz");
		if (!directory.empty()) {
			std::error_code ec;
			std::filesystem::create_directories(directory, ec);
		}
		const std::string name = directory.empty() ? "wiz-build.bin" : "wiz/wiz-build.bin";
		try {
			m_emu->WriteModelSessionResource(name, image);
		} catch (const std::exception& e) {
			AddLog(Sev::Error, std::string("cannot write the image: ") + e.what());
			return;
		}

		const bool was_paused = m_emu->GetPaused();
		m_emu->SetPaused(true);
		std::string error;
		bool loaded = false;
		{
			std::lock_guard<casioemu::FairRecursiveMutex> lock(m_emu->access_mx);
			const std::string previous = m_emu->ModelDefinition.rom_path;
			m_emu->ModelDefinition.rom_path = name;
			loaded = m_emu->chipset.ReloadRom(error);
			if (!loaded)
				m_emu->ModelDefinition.rom_path = previous;
		}
		m_emu->SetPaused(was_paused);
		if (!loaded) {
			AddLog(Sev::Error, "the emulator refused the image: " + error);
			return;
		}
		stock_rom_ = stock;
		AddLog(Sev::Note, "loaded into the running model");
	}

	void RestoreStockRom() {
		if (!m_emu)
			return;
		const std::string stock = stock_rom_.empty() ? StockRomPath() : stock_rom_;
		if (stock.empty()) {
			AddLog(Sev::Error, "no stock ROM path is known");
			return;
		}
		// An in-place patch overwrote the stock resource; put the saved copy back.
		if (m_emu->HasModelResource(stock + ".orig")) {
			try {
				m_emu->WriteModelSessionResource(stock, m_emu->ReadModelResource(stock + ".orig"));
			} catch (const std::exception&) {
			}
		}
		const bool was_paused = m_emu->GetPaused();
		m_emu->SetPaused(true);
		std::string error;
		bool loaded = false;
		{
			std::lock_guard<casioemu::FairRecursiveMutex> lock(m_emu->access_mx);
			m_emu->ModelDefinition.rom_path = stock;
			loaded = m_emu->chipset.ReloadRom(error);
		}
		m_emu->SetPaused(was_paused);
		// Show the stock image's own power-on screen, not the leftover state of
		// the patched program.
		if (loaded)
			m_emu->ResetToMainMenu();
		AddLog(loaded ? Sev::Note : Sev::Error,
			   loaded ? "the stock ROM is loaded again" : "cannot reload the stock ROM: " + error);
	}

	void DoPreprocess() {
		const std::string src = editor_.GetText();
		try {
			if (EffectiveLang() == "rsc") {
				log_.clear();
				AddLog(Sev::Note, "RSC/RAC source is passed to RAC unchanged");
				AddLog(Sev::Note, "--- source sent to RAC ---");
				int line = 0;
				for (const std::string& item : SplitLines(src))
					log_.push_back({Sev::Note, wiz::fmt("%4d  %s", ++line, item.c_str())});
				return;
			}
			const wiz::Target& tg = wiz::get_target(TargetName());
			std::string text = EffectiveLang() == "cwiz"
								   ? wiz::select_sections(wiz::preprocess_cwiz(src, file_name_, tg.name), tg)
								   : wiz::select_sections(src, tg);
			log_.clear();
			AddLog(Sev::Note, DumpDataDir());
			AddLog(Sev::Note, "--- preprocessed source ---");
			int line = 0;
			for (const std::string& item : SplitLines(text))
				log_.push_back({Sev::Note, wiz::fmt("%4d  %s", ++line, item.c_str())});
		} catch (const wiz::CompileError& e) {
			AddLog(Sev::Error, wiz::fmt("preprocess: %s (line %d)", e.what(), e.line));
		} catch (const std::exception& e) {
			AddLog(Sev::Error, std::string("preprocess: ") + e.what());
		}
	}

	std::string DumpDataDir() const { return "data files: " + wiz::data_dir(); }

	// Adopt a source's own #pad/#nopad value when a file or example is loaded;
	// the UI slider then starts from the value the source asks for.
	void SyncPadFromSource(const std::string& text) {
		std::istringstream in(text);
		std::string line;
		while (std::getline(in, line)) {
			const size_t first = line.find_first_not_of(" \t");
			if (first == std::string::npos || line[first] != '#')
				continue;
			std::istringstream rest(line.substr(first + 1));
			std::string directive;
			rest >> directive;
			if (directive == "pad") {
				int value = 0;
				if (rest >> value)
					rop_pad_ = std::clamp(value, 0, 4096);
			} else if (directive == "nopad") {
				rop_pad_ = 0;
			}
		}
	}

	void SaveSource() {
		std::string directory = m_emu ? m_emu->GetModelFilePath("wiz") : std::string();
		if (directory.empty())
			directory = "wiz";
		std::error_code ec;
		std::filesystem::create_directories(directory, ec);
		src_path_ = (std::filesystem::path(directory) / std::string(file_name_)).string();
		WriteFile(src_path_, editor_.GetText());
		MarkSaved();
		AddLog(Sev::Note, "saved " + src_path_);
	}

	void LoadSource() {
		std::string directory = m_emu ? m_emu->GetModelFilePath("wiz") : std::string();
		if (directory.empty())
			directory = "wiz";
		const std::string path = (std::filesystem::path(directory) / std::string(file_name_)).string();
		std::ifstream stream(path, std::ios::binary);
		if (!stream) {
			AddLog(Sev::Error, "cannot open " + path);
			return;
		}
		std::string text{std::istreambuf_iterator<char>{stream}, std::istreambuf_iterator<char>{}};
		editor_.SetText(text);
		ApplyLanguageForDocument();
		MarkSaved();
		SyncPadFromSource(text);
		src_path_ = path;
		AddLog(Sev::Note, "loaded " + path);
	}

	void LoadExample(const std::filesystem::path& path) {
		working_dir_ = path.parent_path().string();
		std::ifstream stream(path, std::ios::binary);
		if (!stream) {
			AddLog(Sev::Error, "cannot open " + path.string());
			return;
		}
		std::string text{std::istreambuf_iterator<char>{stream}, std::istreambuf_iterator<char>{}};
		editor_.SetText(text);
		SyncPadFromSource(text);
		editor_.SetCursorPosition(TextEditor::Coordinates());

		const std::string name = path.filename().string();
		std::snprintf(file_name_, sizeof file_name_, "%s", name.c_str());
		const std::string ext = path.extension().string();
		lang_idx_ = (ext == ".wz") ? 1 : (ext == ".rsc" ? 3 : 2);
		ApplyLanguageForDocument();
		MarkSaved();
		if (ext == ".cwapplink") {
			target_idx_ = 2;
			picked_target_ = true;
		}

		const bool is_rop = text.find("#rop") != std::string::npos;
		const bool is_880 = text.find("880") != std::string::npos &&
		                    text.find("#for") != std::string::npos;
		if (text.find("#cwapp") != std::string::npos)
			target_idx_ = 2;
		else if (ext == ".rsc" || is_rop)
			target_idx_ = is_880 ? 4 : 3;
		else
			target_idx_ = is_880 ? 0 : 1;
		// Keep the target the example asks for instead of re-deriving it from
		// the model that happens to be running.
		picked_target_ = true;

		built_ok_ = false;
		rop_launcher_hex_.clear();
		diags_.clear();
		editor_.SetErrorMarkers({});
		AddLog(Sev::Note, "loaded example " + name);
	}

	static std::string ExampleCategoryLabel(std::string name) {
		std::replace(name.begin(), name.end(), '_', ' ');
		if (!name.empty())
			name[0] = (char)std::toupper((unsigned char)name[0]);
		return name;
	}

	static std::string ExampleFileLabel(const std::filesystem::path& path) {
		const std::string ext = path.extension().string();
		if (ext == ".cwapplink") return path.stem().string() + "  (CWapp project)";
		return path.stem().string() + "  (" + (ext == ".wz" ? "Wiz" : (ext == ".rsc" ? "RSC/RAC" : "CWiz")) + ")";
	}

	static std::set<std::string> NestedExampleNames(const std::filesystem::path& root) {
		std::set<std::string> names;
		std::error_code ec;
		for (std::filesystem::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
			if (!it->is_regular_file(ec) || it->path().parent_path() == root)
				continue;
			const std::string ext = it->path().extension().string();
			if (ext == ".wz" || ext == ".cwiz" || ext == ".rsc" || ext == ".cwapplink")
				names.insert(it->path().filename().string());
		}
		return names;
	}

	void RenderExampleDir(const std::filesystem::path& dir, bool root,
	                      const std::set<std::string>& nested) {
		std::error_code ec;
		std::vector<std::filesystem::path> dirs;
		std::vector<std::filesystem::path> files;
		for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
			if (it->is_directory(ec)) {
				dirs.push_back(it->path());
			} else if (it->is_regular_file(ec)) {
				const std::string ext = it->path().extension().string();
				if (ext != ".wz" && ext != ".cwiz" && ext != ".rsc" && ext != ".cwapplink")
					continue;
				if (root && nested.count(it->path().filename().string()))
					continue;
				files.push_back(it->path());
			}
		}
		std::sort(dirs.begin(), dirs.end());
		std::sort(files.begin(), files.end());

		for (const auto& sub : dirs) {
			ImGui::PushID(sub.filename().string().c_str());
			if (ImGui::BeginMenu(ExampleCategoryLabel(sub.filename().string()).c_str())) {
				RenderExampleDir(sub, false, nested);
				ImGui::EndMenu();
			}
			ImGui::PopID();
		}
		for (const auto& file : files) {
			ImGui::PushID(file.string().c_str());
			if (ImGui::MenuItem(ExampleFileLabel(file).c_str()))
				LoadExample(file);
			ImGui::PopID();
		}
	}

	void RenderExamplesMenu() {
		const std::string root = WizExamplesDir();
		std::error_code ec;
		if (!std::filesystem::is_directory(root, ec)) {
			ImGui::MenuItem("(examples not found)", nullptr, false, false);
			return;
		}
		if (ImGui::MenuItem("Reset Examples")) {
			ResetExamplesToBundled();
			AddLog(Sev::Note, "examples restored from the app bundle");
		}
		ImGui::Separator();
		const std::set<std::string> nested = NestedExampleNames(root);
		RenderExampleDir(root, true, nested);
	}

	// ------------------------------------------------------------ chrome
	void RefreshEditorPalette() {
		const bool dark = ThemeManager::Instance().IsDarkMode();
		if (dark == palette_dark_ && palette_ready_)
			return;
		palette_dark_ = dark;
		palette_ready_ = true;
		editor_.SetPalette(dark ? TextEditor::GetDarkPalette() : TextEditor::GetLightPalette());
	}

	static void ChooserLabel(const char* text) {
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(text);
		ImGui::SameLine();
	}

	void RenderMenuBar() {
		if (!ImGui::BeginMenuBar())
			return;
		if (ImGui::BeginMenu("File")) {
			if (ImGui::MenuItem("New CWiz sample (.cwiz)", "Ctrl+N", false, true)) {
				std::snprintf(file_name_, sizeof file_name_, "%s", "program.cwiz");
				lang_idx_ = 2;
				editor_.SetText(kSampleCwiz);
				ApplyLanguageForDocument();
				MarkSaved();
			}
			if (ImGui::MenuItem("New Wiz sample (.wz)", nullptr, false, true)) {
				std::snprintf(file_name_, sizeof file_name_, "%s", "program.wz");
				lang_idx_ = 1;
				editor_.SetText(kSampleWiz);
				ApplyLanguageForDocument();
				MarkSaved();
			}
			if (ImGui::MenuItem("New RSC program (.rsc)", nullptr, false, true)) {
				std::snprintf(file_name_, sizeof file_name_, "%s", "program.rsc");
				lang_idx_ = 3;
				target_idx_ = 3;
				editor_.SetLanguageDefinition(MakeRscLanguage());
				editor_.SetText(casioemu::wizui::kRscProgramTemplate);
				MarkSaved();
				AddLog(Sev::Note, "new RSC program - use the dedicated RSC Compiler window for the full RAC IDE");
			}
			if (ImGui::MenuItem("Save", "Ctrl+S"))
				SaveSource();
			if (ImGui::MenuItem("Load", "Ctrl+O"))
				LoadSource();
			if (ImGui::BeginMenu("Examples"))
			{
				RenderExamplesMenu();
				ImGui::EndMenu();
			}
			ImGui::Separator();
			if (ImGui::MenuItem("Build", "F5"))
				DoBuild(false);
			if (ImGui::MenuItem("Build & Run", "Ctrl+F5"))
				DoBuild(true);
			ImGui::Separator();
			if (ImGui::MenuItem("Preprocess"))
				DoPreprocess();
			if (ImGui::MenuItem("Lint", "Ctrl+L"))
				RunLint();
			ImGui::EndMenu();
		}
		if (ImGui::BeginMenu("Calculator")) {
			if (ImGui::MenuItem("Patch ROM (slot)"))
				PatchCurrentROM();
			if (ImGui::MenuItem("Patch original ROM", nullptr, false, Is580()))
				PatchCurrentROM(true);
			if (ImGui::MenuItem("Custom ROM...", nullptr, false, Is580()))
				SystemDialogs::OpenFileDialog([this](std::filesystem::path f) {
					PatchCurrentROM(false, f.string());
				});
			ImGui::Separator();
			const bool is880 =
				m_emu && m_emu->ModelDefinition.model_name.find("880") != std::string::npos;
			if (ImGui::MenuItem("Add Modes...", nullptr, false, Is580() || is880))
				OpenAddModesWindow();
			if (ImGui::MenuItem("Stock ROM", nullptr, false, !StockRomPath().empty()))
				RestoreStockRom();
			ImGui::EndMenu();
		}
		if (ImGui::BeginMenu("Help")) {
			ImGui::MenuItem("Wiz reference: docs/GUIDE.md", nullptr, false, false);
			ImGui::MenuItem("Built-ins: docs/API.md", nullptr, false, false);
			ImGui::EndMenu();
		}
		ImGui::EndMenuBar();
	}

	void RenderToolbar() {
		// Row 1: what we are editing and for which machine.  The Model combo is
		// only shown when ModelCatalog is present; otherwise Target is the model
		// chooser, exactly as before.
		ChooserLabel("Target");
		float target_width = 0.0f;
		for (const auto& choice : kTargets)
			target_width = std::max(target_width, ImGui::CalcTextSize(choice.label).x);
		target_width += ImGui::GetFrameHeight() + 18.0f;
		ImGui::SetNextItemWidth(target_width);
		if (ImGui::BeginCombo("##wiz_target", kTargets[target_idx_].label)) {
			for (int i = 0; i < IM_ARRAYSIZE(kTargets); ++i) {
				const bool selected = i == target_idx_;
				if (ImGui::Selectable(kTargets[i].label, selected)) {
					target_idx_ = i;
					model_choice_ = -1;   // an explicit target wins over a catalog model
				}
				if (selected)
					ImGui::SetItemDefaultFocus();
			}
			ImGui::EndCombo();
		}

		const auto catalog_models = casioemu::wizui::CatalogModels();
		if (!catalog_models.empty()) {
			ImGui::SameLine();
			ImGui::TextDisabled("|");
			ImGui::SameLine();
			ChooserLabel("Model");
			ImGui::SetNextItemWidth(170.0f);
			const bool following = model_choice_ < 0 || static_cast<size_t>(model_choice_) >= catalog_models.size();
			const std::string model_label = following
				? "Follow session"
				: catalog_models[static_cast<size_t>(model_choice_)].name;
			if (ImGui::BeginCombo("##wiz_model", model_label.c_str())) {
				if (ImGui::Selectable("Follow session", following))
					model_choice_ = -1;
				for (size_t i = 0; i < catalog_models.size(); ++i) {
					const bool selected = static_cast<int>(i) == model_choice_;
					if (ImGui::Selectable(catalog_models[i].name.c_str(), selected)) {
						model_choice_ = static_cast<int>(i);
						ApplyCatalogModel(i);
					}
					if (selected)
						ImGui::SetItemDefaultFocus();
				}
				ImGui::EndCombo();
			}
			if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
				ImGui::BeginTooltip();
				ImGui::TextUnformatted("Choose a model from ModelCatalog; Wiz maps it to the closest ClassWiz target.");
				ImGui::EndTooltip();
			}
		}

		ImGui::SameLine();
		ImGui::TextDisabled("|");
		ImGui::SameLine();
		ChooserLabel("Language");
		ImGui::SetNextItemWidth(170.0f);
		if (ImGui::BeginCombo("##wiz_language", kLanguages[lang_idx_])) {
			for (int i = 0; i < IM_ARRAYSIZE(kLanguages); ++i) {
				const bool selected = i == lang_idx_;
				if (ImGui::Selectable(kLanguages[i], selected)) {
					lang_idx_ = i;
					ApplyLanguageForDocument();
				}
				if (selected)
					ImGui::SetItemDefaultFocus();
			}
			ImGui::EndCombo();
		}
		ImGui::SameLine();
		ChooserLabel("File");
		ImGui::SetNextItemWidth(190.0f);
		if (ImGui::InputText("##wiz_file", file_name_, sizeof(file_name_)))
			dirty_ = true;   // renaming an unsaved document is an edit

		// Row 2: actions.  Wrap before the buttons if the first row filled the
		// window instead of letting controls fall off the right edge.
		if (ImGui::GetCursorPosX() + 430.0f > ImGui::GetWindowContentRegionMax().x)
			ImGui::NewLine();

		// Primary actions: green when the last build succeeded, red otherwise,
		// matching the Rop Compiler's compile button.
		const bool ok = built_ok_;
		ImGui::PushStyleColor(ImGuiCol_Button, ok ? ImVec4(0.15f, 0.55f, 0.15f, 1.0f)
												 : ImVec4(0.55f, 0.12f, 0.12f, 1.0f));
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ok ? ImVec4(0.20f, 0.70f, 0.20f, 1.0f)
														 : ImVec4(0.70f, 0.18f, 0.18f, 1.0f));
		ImGui::PushStyleColor(ImGuiCol_ButtonActive, ok ? ImVec4(0.10f, 0.45f, 0.10f, 1.0f)
														: ImVec4(0.45f, 0.08f, 0.08f, 1.0f));
		if (ImGui::Button("Build"))
			DoBuild(false);
		ImGui::PopStyleColor(3);
		if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
			ImGui::BeginTooltip();
			ImGui::TextDisabled("F5 / Ctrl+B");
			ImGui::EndTooltip();
		}
		ImGui::SameLine();
		if (ImGui::Button("Build & Run"))
			DoBuild(true);
		if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
			ImGui::BeginTooltip();
			ImGui::TextDisabled("Ctrl+F5");
			ImGui::EndTooltip();
		}
		ImGui::SameLine();
		ImGui::TextDisabled("|");
		ImGui::SameLine();
		if (ImGui::Button("Lint"))
			RunLint();
		ImGui::SameLine();
		if (ImGui::Button("Preprocess"))
			DoPreprocess();
		ImGui::SameLine();
		{
			const std::string save_label = DocumentModified() ? "Save*" : "Save";
			if (ImGui::Button(save_label.c_str()))
				SaveSource();
		}
		ImGui::SameLine();
		if (ImGui::Button("Load"))
			LoadSource();
		if (!rop_launcher_hex_.empty()) {
			ImGui::SameLine();
			if (ImGui::Button("Copy launcher"))
				ImGui::SetClipboardText(rop_launcher_hex_.c_str());
			if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
				ImGui::BeginTooltip();
				ImGui::TextDisabled("Copy the %zu-byte launcher hex", rop_launcher_.size());
				ImGui::EndTooltip();
			}
		}

		if (Is580()) {
			ImGui::SameLine();
			ImGui::TextDisabled("|");
			ImGui::SameLine();
			ChooserLabel("Slot");
			ImGui::SetNextItemWidth(58.0f);
			ImGui::Combo("##wiz_slot", &slot_, "1\0" "2\0" "3\0" "4\0" "5\0" "6\0"
												  "7\0" "8\0" "9\0" "A\0" "B\0" "C\0");
			ImGui::SameLine();
			if (ImGui::Button("Patch ROM"))
				PatchCurrentROM();
			if (!StockRomPath().empty()) {
				ImGui::SameLine();
				if (ImGui::Button("Stock ROM"))
					RestoreStockRom();
			}
		}
	}

	void RenderSourcePanel(float height) {
		ImGui::BeginChild("##wiz_source_panel", ImVec2(-1, height), true);

		// Document tab strip.  The shell already shows the tool tab; this strip
		// identifies the *document* inside it, its language, target and dirty
		// state, so a CWiz/RSC file is never ambiguous.
		const float tab_height = ImGui::GetFrameHeight() + 6.0f;
		ImGui::BeginChild("##wiz_tabstrip", ImVec2(-1, tab_height), false,
			ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
		const bool modified = DocumentModified();
		const std::string tab_label = wiz::fmt("%s%s", file_name_, modified ? "*" : "");
		ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_FrameBg));
		if (ImGui::Button(tab_label.c_str(), ImVec2(std::min(260.0f, ImGui::CalcTextSize(tab_label.c_str()).x + 24.0f), 0.0f))) {
			// A single-document editor: clicking the tab focuses the source.
			ImGui::SetKeyboardFocusHere(0);
		}
		ImGui::PopStyleColor();
		if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
			ImGui::BeginTooltip();
			ImGui::TextUnformatted(modified ? "The document has unsaved changes (Ctrl+S)."
										   : "The document matches the last save.");
			ImGui::EndTooltip();
		}
		const std::string badges = wiz::fmt("%s  |  %s", CurrentLanguageLabel(), kTargets[target_idx_].label);
		const float badge_width = ImGui::CalcTextSize(badges.c_str()).x + 8.0f;
		ImGui::SameLine();
		ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(),
			ImGui::GetWindowContentRegionMax().x - badge_width));
		ImGui::TextDisabled("%s", badges.c_str());
		ImGui::EndChild();
		ImGui::Separator();

		const float status_height = 2.0f * ImGui::GetTextLineHeightWithSpacing() + 4.0f;
		const float editor_height = std::max(80.0f, ImGui::GetContentRegionAvail().y - status_height);
		editor_.Render("##wiz_source", ImVec2(-1, editor_height), true);
		SyncDirty();

		const auto cursor = editor_.GetCursorPosition();
		ImGui::TextDisabled("Ln %d, Col %d   |   %d lines   |   %s", cursor.mLine + 1,
			cursor.mColumn + 1, editor_.GetTotalLines(), CurrentLanguageLabel());
		const std::string status = StatusSummary();
		ImGui::TextDisabled("%s   |   %s", modified ? "modified" : "saved", status.c_str());
		ImGui::EndChild();
	}

	void RenderClearRamSection() {
		static char ram_addr_str[32] = "E9E0";
		static int ram_size_int = 256;
		ImGui::PushItemWidth(80);
		ImGui::InputText("Addr", ram_addr_str, sizeof(ram_addr_str), ImGuiInputTextFlags_CharsHexadecimal);
		ImGui::PopItemWidth();
		ImGui::SameLine();
		ImGui::SetNextItemWidth(120);
		if (ImGui::InputInt("Size", &ram_size_int)) ram_size_int = std::max(1, std::min(ram_size_int, 65536));
		ImGui::SameLine();
		if (ImGui::Button("Clear RAM")) {
			uint32_t addr = 0;
			std::istringstream ss(ram_addr_str);
			if (ss >> std::hex >> addr) {
				for (int i = 0; i < ram_size_int; ++i) if (m_emu && me_mmu) me_mmu->WriteData(addr + i, 0, true);
				AddLog(Sev::Note, wiz::fmt("cleared RAM [%04X] %d bytes", addr, ram_size_int));
			} else {
				AddLog(Sev::Error, "Clear RAM: invalid hex address");
			}
		}
	}

	void RenderOutputPanel(float height) {
		ImGui::BeginChild("##wiz_output_panel", ImVec2(-1, height), true);
		ImGui::TextUnformatted("Build output");
		ImGui::SameLine();
		ImGui::TextDisabled("%s", built_ok_ ? "last build: ok" : "last build: not run or failed");
		ImGui::Separator();

		// Always visible so the padding control is discoverable; it is only
		// active for ROP payloads.
		const bool rop_mode = IsRopTarget() || wiz::source_is_rop(editor_.GetText()) ||
			!rop_bytes_.empty();
		{
			ImGui::AlignTextToFramePadding();
			ImGui::TextUnformatted("00 padding");
			if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
				ImGui::BeginTooltip();
				ImGui::TextDisabled("Zero bytes appended after the ROP payload.\nRebuild to apply.");
				ImGui::EndTooltip();
			}
			ImGui::SameLine();
			if (!rop_mode)
				ImGui::BeginDisabled();
			ImGui::SetNextItemWidth(110.0f);
			ImGui::SliderInt("##wiz_rop_pad", &rop_pad_, 0, 4096, "%d bytes");
			rop_pad_ = std::clamp(rop_pad_, 0, 4096);
			ImGui::SameLine();
			if (ImGui::Button("-##wiz_rop_pad", ImVec2(24.0f, 0.0f)))
				rop_pad_ = std::max(0, rop_pad_ - 16);
			ImGui::SameLine();
			if (ImGui::Button("+##wiz_rop_pad", ImVec2(24.0f, 0.0f)))
				rop_pad_ = std::min(4096, rop_pad_ + 16);
			if (!rop_mode)
				ImGui::EndDisabled();
			if (!rop_mode) {
				ImGui::SameLine();
				ImGui::TextDisabled("(ROP only)");
			}
			ImGui::Separator();
		}

		if (ImGui::BeginTabBar("##wiz_output_tabs")) {
			if (ImGui::BeginTabItem("Log")) {
				if (ImGui::Button("Clear"))
					log_.clear();
				ImGui::SameLine();
				if (ImGui::Button("Copy"))
					ImGui::SetClipboardText(LogText().c_str());
				ImGui::Separator();

				ImGui::BeginChild("##wiz_log", ImVec2(-1, -1), false);
				for (const auto& item : log_) {
					ImGui::PushStyleColor(ImGuiCol_Text, DiagColor(item.first));
					ImGui::TextWrapped("%s", item.second.c_str());
					ImGui::PopStyleColor();
				}
				if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY())
					ImGui::SetScrollHereY(1.0f);
				ImGui::EndChild();
				ImGui::EndTabItem();
			}
			if (ImGui::BeginTabItem("Result")) {
				RenderResultTab();
				ImGui::EndTabItem();
			}
			ImGui::EndTabBar();
		}
		ImGui::EndChild();
	}

	void RenderDiagnosticsPanel(float height) {
		ImGui::BeginChild("##wiz_diagnostics_panel", ImVec2(-1, height), true);
		ImGui::TextUnformatted("Diagnostics");
		ImGui::SameLine();
		if (ImGui::SmallButton("Lint now"))
			RunLint();
		ImGui::SameLine();
		if (ImGui::SmallButton("Clear")) {
			diags_.clear();
			editor_.SetErrorMarkers({});
			editor_.SetDiagnosticMarkers({});
		}
		ImGui::SameLine();
		ImGui::TextDisabled("compiler diagnostics + style rules");

		// Coloured count chips double as filters, so a noisy lint run can be
		// narrowed to errors without scrolling past notes.
		const auto counts = casioemu::wizui::CountDiagnostics(diags_);
		ImGui::Separator();
		const char* filters[] = {"All", "Problems", "Errors"};
		for (int i = 0; i < 3; ++i) {
			if (i) ImGui::SameLine();
			const bool active = diag_filter_ == i;
			if (active)
				ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
			if (ImGui::SmallButton(filters[i]))
				diag_filter_ = i;
			if (active)
				ImGui::PopStyleColor();
		}
		ImGui::SameLine();
		{
			ImGui::PushStyleColor(ImGuiCol_Text, DiagColor(Sev::Error));
			ImGui::Text("%d E", counts.errors);
			ImGui::PopStyleColor();
		}
		ImGui::SameLine();
		{
			ImGui::PushStyleColor(ImGuiCol_Text, DiagColor(Sev::Warning));
			ImGui::Text("%d W", counts.warnings);
			ImGui::PopStyleColor();
		}
		ImGui::SameLine();
		{
			ImGui::PushStyleColor(ImGuiCol_Text, DiagColor(Sev::Note));
			ImGui::Text("%d N", counts.notes);
			ImGui::PopStyleColor();
		}
		if (diags_.empty())
			ImGui::TextColored(ImVec4(0.35f, 0.85f, 0.35f, 1.0f), "No diagnostics.");

		ImGui::BeginChild("##wiz_lint", ImVec2(-1, -1), false);
		for (size_t i = 0; i < diags_.size(); ++i) {
			const Diag& d = diags_[i];
			if (!DiagPassesFilter(d.sev))
				continue;
			ImGui::PushID(static_cast<int>(i));
			ImGui::PushStyleColor(ImGuiCol_Text, DiagColor(d.sev));
			ImGui::TextUnformatted(SevName(d.sev));
			ImGui::PopStyleColor();
			ImGui::SameLine();
			if (d.line > 0 && ImGui::SmallButton(wiz::fmt("%s:%d:%d", file_name_, d.line, d.col).c_str()))
				editor_.SetCursorPosition({d.line - 1, std::max(0, d.col - 1)});
			else if (d.line <= 0)
				ImGui::TextDisabled("%s", file_name_);
			ImGui::SameLine();
			ImGui::TextWrapped("%s", d.msg.c_str());
			ImGui::PopID();
		}
		ImGui::EndChild();
		ImGui::EndChild();
	}

	void HandleShortcuts() {
		const ImGuiIO& io = ImGui::GetIO();
		const bool mod = io.ConfigMacOSXBehaviors ? (io.KeySuper || io.KeyCtrl) : io.KeyCtrl;
		// Build: F5 builds, Ctrl/Super+F5 builds and runs (F5 alone keeps the
		// historical meaning), Ctrl+B is a familiar editor alternative.
		if (ImGui::IsKeyPressed(ImGuiKey_F5))
			DoBuild(mod);
		if (mod && ImGui::IsKeyPressed(ImGuiKey_B))
			DoBuild(false);
		if (mod && ImGui::IsKeyPressed(ImGuiKey_L))
			RunLint();
		if (mod && ImGui::IsKeyPressed(ImGuiKey_S))
			SaveSource();
		if (mod && ImGui::IsKeyPressed(ImGuiKey_O))
			LoadSource();
		if (mod && ImGui::IsKeyPressed(ImGuiKey_N)) {
			std::snprintf(file_name_, sizeof file_name_, "%s", "program.cwiz");
			lang_idx_ = 2;
			editor_.SetText(kSampleCwiz);
			ApplyLanguageForDocument();
			MarkSaved();
			AddLog(Sev::Note, "new CWiz sample");
		}
		if (mod && io.KeyShift && ImGui::IsKeyPressed(ImGuiKey_E)) {
			diags_.clear();
			editor_.SetErrorMarkers({});
			editor_.SetDiagnosticMarkers({});
			AddLog(Sev::Note, "diagnostics cleared");
		}
	}

	void RenderResultTab() {
		if (!built_ok_ && rop_bytes_.empty()) {
			ImGui::TextDisabled("No build result yet. Run Build & Run first.");
			return;
		}
		if (!rop_bytes_.empty()) {
			ImGui::Separator();
			ImGui::Text("ROP payload @ %04X (%zu bytes)", rop_base_, rop_bytes_.size());
			ImGui::Text("Launcher @ %04X (%zu bytes)  hex: %s",
				rop_launcher_base_, rop_launcher_.size(), rop_launcher_hex_.c_str());
			ImGui::SameLine();
			if (ImGui::Button("Copy launcher"))
				ImGui::SetClipboardText(rop_launcher_hex_.c_str());
			ImGui::Separator();
		}
		if (!last_build_.rom.empty()) {
			if (ImGui::Button("Download .bin")) {
				std::string preferred = std::filesystem::path(file_name_).stem().string();
				if (preferred.empty())
					preferred = "program";
				preferred += ".bin";
				auto rom = last_build_.rom;
				SystemDialogs::SaveFileDialog(preferred, [this, rom = std::move(rom)](std::filesystem::path path) {
					std::ofstream out(path, std::ios::binary);
					if (!out.is_open()) {
						AddLog(Sev::Error, "cannot open " + path.string() + " for writing");
						return;
					}
					out.write(reinterpret_cast<const char*>(rom.data()),
						static_cast<std::streamsize>(rom.size()));
					if (!out) {
						AddLog(Sev::Error, "failed while writing " + path.string());
						return;
					}
					AddLog(Sev::Note, wiz::fmt("saved %s (%zu bytes)", path.string().c_str(), rom.size()));
				});
			}
			ImGui::SameLine();
			if (ImGui::Button("Export package")) {
				show_export_popup_ = true;
				export_password_[0] = '\0';
				export_metadata_error_.clear();
				RefreshExportMetadata();
			}
			ImGui::SameLine();
			if (ImGui::Button("Copy hex")) {
				std::string hex;
				for (uint8_t b : last_build_.rom) {
					char buf[4];
					snprintf(buf, sizeof(buf), "%02X ", b);
					hex += buf;
				}
				ImGui::SetClipboardText(hex.c_str());
			}
		}
		if (!rop_bytes_.empty()) {
			if (!last_asm_listing_.empty() && ImGui::Button("Download .asm")) {
				std::string preferred = std::filesystem::path(file_name_).stem().string();
				if (preferred.empty())
					preferred = "program";
				preferred += ".asm";
				auto text = last_asm_listing_;
				SystemDialogs::SaveFileDialog(preferred, [this, text = std::move(text)](std::filesystem::path path) {
					std::ofstream out(path, std::ios::binary);
					if (!out.is_open()) {
						AddLog(Sev::Error, "cannot open " + path.string());
						return;
					}
					out.write(text.data(), static_cast<std::streamsize>(text.size()));
					if (!out) {
						AddLog(Sev::Error, "failed while writing " + path.string());
						return;
					}
					AddLog(Sev::Note, wiz::fmt("saved %s (%zu bytes)", path.string().c_str(), text.size()));
				});
			}
			if (!last_asm_listing_.empty())
				ImGui::SameLine();
			std::string hex;
			for (uint8_t b : rop_bytes_) {
				char buf[4];
				snprintf(buf, sizeof(buf), "%02X ", b);
				hex += buf;
			}
			ImGui::TextWrapped("%s", hex.c_str());
		}

		if (show_export_popup_) {
			ImGui::OpenPopup("Export package###wiz_export_package");
			show_export_popup_ = false;
		}
		if (ImGui::BeginPopupModal("Export package###wiz_export_package", nullptr,
				ImGuiWindowFlags_AlwaysAutoResize)) {
			ImGui::TextWrapped("Export the current model and compiled program as a .package file.");
			ImGui::Spacing();
			ImGui::Checkbox("Encrypt with password", &export_encrypt_);
			if (export_encrypt_) {
				ImGui::InputText("Password", export_password_, sizeof(export_password_),
					ImGuiInputTextFlags_Password);
				if (export_password_[0] == '\0')
					ImGui::TextColored(UIHelpers::kColorWarning, "Enter a password or turn encryption off.");
			}
			ImGui::Spacing();
			ImGui::TextDisabled("The package contains the model ROM, flash, interface, and metadata.");
			ImGui::Separator();

			ImGui::TextUnformatted("Metadata");
			ImGui::TextDisabled("Edit model name, key labels, sprites, status indicators, display settings, hardware fields, paths, and extra values.");
			ImGui::TextDisabled("ROM, RAM, flash, and interface bytes are not editable here.");
			ImGui::SameLine();
			if (ImGui::SmallButton("Reset from model"))
				RefreshExportMetadata();
			ImGui::BeginChild("##export_metadata_editor", ImVec2(760, 260), true);
			ImGui::InputTextMultiline("##export_metadata_json", export_metadata_,
				sizeof(export_metadata_), ImVec2(-1.0f, -1.0f));
			ImGui::EndChild();
			if (!export_metadata_error_.empty())
				ImGui::TextColored(UIHelpers::kColorError, "%s", export_metadata_error_.c_str());
			ImGui::Separator();

			const bool can_export = !export_encrypt_ || export_password_[0] != '\0';
			if (ImGui::Button("Export", ImVec2(120, 0)) && can_export) {
				casioemu::ModelInfo metadata;
				if (!ParseExportMetadata(metadata)) {
					// Keep the dialog open so the JSON error stays visible.
				}
				else {
					std::string password = export_password_;
					std::fill(std::begin(export_password_), std::end(export_password_), '\0');
					ImGui::CloseCurrentPopup();
					ExportPackage(password, metadata);
				}
			}
			ImGui::SameLine();
			if (ImGui::Button("Cancel", ImVec2(120, 0))) {
				std::fill(std::begin(export_password_), std::end(export_password_), '\0');
				ImGui::CloseCurrentPopup();
			}
			ImGui::EndPopup();
		}
	}

	void RefreshExportMetadata() {
		export_metadata_error_.clear();
		if (!m_emu)
			return;
		casioemu::ModelInfo info = m_emu->ModelDefinition;
		info.rom_path = StockRomPath();
		try {
			std::ostringstream out;
			casioemu::WriteModelInfoJson(out, info);
			const std::string text = out.str();
			const size_t length = std::min(text.size(), sizeof(export_metadata_) - 1);
			std::memcpy(export_metadata_, text.data(), length);
			export_metadata_[length] = '\0';
		}
		catch (const std::exception& error) {
			export_metadata_error_ = std::string("cannot serialize metadata: ") + error.what();
		}
	}

	bool ParseExportMetadata(casioemu::ModelInfo& info) {
		try {
			std::istringstream input{ std::string(export_metadata_) };
			casioemu::ReadModelInfoJson(input, info);
			if (info.rom_path.empty())
				throw std::runtime_error("rom_path must not be empty");
			export_metadata_error_.clear();
			return true;
		}
		catch (const std::exception& error) {
			export_metadata_error_ = std::string("metadata error: ") + error.what();
			return false;
		}
	}

	void ExportPackage(const std::string& password, const casioemu::ModelInfo& metadata) {
		if (!m_emu) {
			AddLog(Sev::Error, "no running model to export");
			return;
		}
		if (last_build_.rom.empty()) {
			AddLog(Sev::Error, "no compiled ROM to export");
			return;
		}

		const std::string stock = StockRomPath();
		if (stock.empty()) {
			AddLog(Sev::Error, "this model has no ROM file to export");
			return;
		}

		std::vector<uint8_t> rom;
		try {
			if (last_build_.cwapp_extra) {
				if (!Is580()) {
					AddLog(Sev::Error, "the firmware-app patch is only supported on the fx-580VN X");
					return;
				}
				wiz::CwappLinkResult link = wiz::build_cwapp_single_image(
					last_build_, SourcePath(), m_emu->ReadModelResource(stock), true);
				for (const std::string& warning : link.warnings)
					AddLog(Sev::Warning, warning);
				if (!link.ok) {
					AddLog(Sev::Error, "extra app: " + link.error);
					return;
				}
				rom = std::move(link.rom);
			} else if (last_build_.cwapp) {
				if (!Is580()) {
					AddLog(Sev::Error, "the firmware-app patch is only supported on the fx-580VN X");
					return;
				}
				rom = m_emu->ReadModelResource(stock);
				int patch_slot = slot_ + 1;
				if (const int from_source = SourceMenuSlot(editor_.GetText()))
					patch_slot = from_source;
				wiz::RomPatchReport report = wiz::patch_rom_image(
					std::move(rom), last_build_, patch_slot, true, true);
				for (const std::string& warning : report.warnings)
					AddLog(Sev::Warning, warning);
				if (!report.ok) {
					AddLog(Sev::Error, "patch: " + report.error);
					return;
				}
				rom = std::move(report.rom);
			}
			else {
				rom = last_build_.rom;
				const size_t stock_size = m_emu->ReadModelResource(stock).size();
				if (stock_size && rom.size() > stock_size) {
					AddLog(Sev::Error, wiz::fmt("the image is %zu bytes but the model ROM is only %zu",
						rom.size(), stock_size));
					return;
				}
				if (stock_size && rom.size() < stock_size)
					rom.resize(stock_size, 0xFF);
			}
		}
		catch (const std::exception& error) {
			AddLog(Sev::Error, std::string("cannot read the model ROM: ") + error.what());
			return;
		}

		RomPackage package;
		package.ModelInfo = metadata;
		package.RomData = std::move(rom);
		try {
			if (!package.ModelInfo.flash_path.empty())
				package.FlashData = m_emu->ReadModelResource(package.ModelInfo.flash_path);
			package.InterfaceData = m_emu->ReadModelResource(package.ModelInfo.interface_path);
		}
		catch (const std::exception& error) {
			AddLog(Sev::Error, std::string("cannot read the model resources: ") + error.what());
			return;
		}

		if (!password.empty())
			package.Encrypt(password);

		std::string preferred = std::filesystem::path(file_name_).stem().string();
		if (preferred.empty())
			preferred = "program";
		preferred += ".package";

		SystemDialogs::SaveFileDialog(preferred, [this, package = std::move(package)](std::filesystem::path path) {
			try {
				std::ofstream out(path, std::ios::binary);
				if (!out)
					throw std::runtime_error("cannot create the output file");
				Binary::Write(out, package);
				out.close();
				AddLog(Sev::Note, wiz::fmt("exported %s (%s)",
					path.string().c_str(), package.IsEncrypted ? "password encrypted" : "unencrypted"));
			}
			catch (const std::exception& error) {
				AddLog(Sev::Error, std::string("export failed: ") + error.what());
			}
		});
	}

	std::string LogText() const {
		std::string out;
		for (const auto& item : log_) {
			out += SevName(item.first);
			out += ": ";
			out += item.second;
			out.push_back('\n');
		}
		return out;
	}

	TextEditor editor_;
	bool palette_dark_ = false;
	bool palette_ready_ = false;
	// File state. `TextEditor::IsTextChanged()` only reports the current frame,
	// so a separate snapshot keeps the tab's dirty marker stable between frames.
	std::string saved_text_;
	bool dirty_ = false;
	int diag_filter_ = 0;              // 0 all, 1 errors + warnings, 2 errors only
	int model_choice_ = -1;            // -1 = follow the running session
	int target_idx_ = 0;
	int lang_idx_ = 0;
	int slot_ = 0;
	bool show_export_popup_ = false;
	bool export_encrypt_ = true;
	char export_password_[128]{};
	char export_metadata_[65536]{};
	std::string export_metadata_error_;
	char file_name_[128] = {};
	bool data_dir_set_ = false;
	bool picked_target_ = false;
	bool built_ok_ = false;
	std::vector<std::pair<Sev, std::string>> log_;
	std::vector<Diag> diags_;
	wiz::BuildResult last_build_;
	std::vector<uint8_t> rop_bytes_;
	uint32_t rop_base_ = 0;
	int rop_pad_ = 16;
	std::vector<uint8_t> rop_launcher_;
	uint32_t rop_launcher_base_ = 0;
	std::string rop_launcher_hex_;
	std::string last_build_source_;
	std::string stock_rom_;
	std::string stock_rom_path_;
	std::string original_rom_override_;
	std::string working_dir_;
	std::string bin_path_;
	std::string asm_path_;
	std::string rsc_path_;   // RAC source written by the optional backend
	std::string last_asm_listing_;
	std::string src_path_;
};

}  // namespace

std::string WizExamplesDirectory() {
	return WizExamplesDir();
}

void ResetWizExamples() {
	ResetExamplesToBundled();
}

namespace casioemu::wizui {
namespace {
BuildSummary g_summary;
}
const BuildSummary& GetBuildSummary() { return g_summary; }
void ResetBuildSummary() { g_summary = BuildSummary{}; }
} // namespace casioemu::wizui

UIWindow* CreateToolchainWindow() {
	return new ToolchainWindow();
}
