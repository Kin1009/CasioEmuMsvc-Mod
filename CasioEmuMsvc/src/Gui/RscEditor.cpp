// RscEditor.cpp - dedicated IDE for RAC compiler sources (.rsc).
//
// The Rop Compiler in WizToolchain.cpp can compile CWiz/Wiz sources that embed
// a ROP payload, and it has a minimal RSC mode.  RSC is a language of its own:
// @section / @set / @build directives, `lbl`, `hex`, `adr`, `eval`, gadget
// mnemonics and a launcher chain.  This window edits those files directly and
// compiles them through the existing wiz::build_rop_rac() API.  No compiler
// code is duplicated and no build output format is changed.

#include "RscEditor.h"

#include "WizEditorPanel.hpp"
#include "WizToolchain.h"

#include "Chipset/Chipset.hpp"
#include "Chipset/ePSCpu.h"
#include "Ext/SysDialog.h"
#include "Shell/Shell.h"

#include "common.hpp"
#include "rop.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

using Sev = casioemu::wizui::DiagSeverity;
using casioemu::wizui::DiagColor;
using casioemu::wizui::MakeRscLanguage;
using casioemu::wizui::SourceDiag;

const char* SevName(Sev severity) { return casioemu::wizui::DiagName(severity); }

// ------------------------------------------------------------------ models
struct RacChoice {
	std::string label;
	std::string dir;
	std::string api_model;
	std::string note;
	uint32_t launcher = 0xD180;
};

std::string ApiModelForTarget(const std::string& target) {
	if (target == "cwii" || target == "880") return "880";
	if (target == "cy23d") return "cy23d";
	return "580";
}

uint32_t LauncherForTarget(const std::string& target) {
	return target == "cwii" || target == "880" ? 0x9268 : 0xD180;
}

std::vector<RacChoice> RacChoices() {
	std::vector<RacChoice> choices;
	for (const auto& model : casioemu::wizui::RacModels())
		choices.push_back({model.label, model.dir, model.api_model, model.note, model.launcher});
	// Models discovered by ModelCatalog that own a RAC database but are not in
	// the curated table above are still usable for previews.  The build API is
	// kept on its existing 580/880/cy23d mapping.
	for (const auto& entry : casioemu::wizui::CatalogModels()) {
		if (!entry.rop_supported || entry.rop_model.empty())
			continue;
		const bool known = std::any_of(choices.begin(), choices.end(),
			[&entry](const RacChoice& choice) { return choice.dir == entry.rop_model; });
		if (known)
			continue;
		std::string target = entry.hardware_target;
		if (target.empty()) {
			if (casioemu::wizui::Is880Name(entry.name)) target = "cwii";
			else if (entry.name.find("CY-23D") != std::string::npos) target = "cy23d";
			else target = "cw";
		}
		choices.push_back({entry.name + "  (" + entry.rop_model + ")",
			entry.rop_model, ApiModelForTarget(target),
			"from ModelCatalog; compiler uses the " + ApiModelForTarget(target) + " backend",
			LauncherForTarget(target)});
	}
	return choices;
}

// ------------------------------------------------------------------ helpers
std::string HexBytes(const std::vector<uint8_t>& bytes, size_t per_line = 16) {
	return casioemu::wizui::HexBytes(bytes, per_line);
}

bool WriteFile(const std::string& path, const std::string& data) {
	std::ofstream stream(path, std::ios::binary);
	if (stream && !data.empty())
		stream.write(data.data(), static_cast<std::streamsize>(data.size()));
	return static_cast<bool>(stream);
}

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

// --------------------------------------------------------------- the window
class RscEditorWindow : public UIWindow {
public:
	RscEditorWindow() : UIWindow("RSC Compiler") {
		inital_size = ImVec2(1040, 720);
		flags |= ImGuiWindowFlags_MenuBar;
		editor_.SetLanguageDefinition(MakeRscLanguage());
		editor_.SetText(casioemu::wizui::kRscProgramTemplate);
		MarkSaved();
		AddLog(Sev::Note, "RSC compiler IDE ready - @section.main and @section.launcher are required");
	}

	// Standard UIWindow overlay hooks.  The shell's TransferDocumentToToolchain
	// looks up "Wiz Compiler" by name today; routing .rsc documents here is a
	// one-line addition there (see RscEditor.h).
	bool OpenEditorDocument(const std::string& path, const std::string& text) override {
		const std::filesystem::path source(path);
		const std::string ext = source.extension().string();
		if (ext != ".rsc" && text.find("@section.") == std::string::npos)
			return false;
		std::snprintf(file_name_, sizeof(file_name_), "%s", source.filename().string().c_str());
		working_dir_ = source.parent_path().string();
		editor_.SetText(text);
		editor_.SetLanguageDefinition(MakeRscLanguage());
		MarkSaved();
		ClearResults();
		AddLog(Sev::Note, "opened " + path);
		return true;
	}

	void SetEditorTarget(const std::string& target) override {
		const auto choices = RacChoices();
		for (size_t i = 0; i < choices.size(); ++i) {
			if (choices[i].api_model == target || choices[i].dir == target) {
				model_idx_ = static_cast<int>(i);
				return;
			}
		}
	}

	void SetEditorLanguage(const std::string& language) override {
		if (language == "rsc") {
			editor_.SetLanguageDefinition(MakeRscLanguage());
			AddLog(Sev::Note, "RSC language is always active in the RSC Compiler window");
		}
	}

	void BuildEditorDocument(bool run) override { DoBuild(run); }

	void PreprocessEditorDocument() override {
		log_.clear();
		AddLog(Sev::Note, "source sent verbatim to RAC (" + CurrentChoice().api_model + ")");
		int line = 0;
		for (const std::string& item : SplitLines(editor_.GetText()))
			log_.push_back({Sev::Note, wiz::fmt("%4d  %s", ++line, item.c_str())});
	}

	void LintEditorDocument() override { RunLint(); }

	bool CopyBuildLauncher() override {
		if (launcher_.empty())
			return false;
		ImGui::SetClipboardText(HexBytes(launcher_).c_str());
		AddLog(Sev::Note, "launcher copied to clipboard");
		return true;
	}

	void RenderCore() override {
		RefreshPalette();
		RenderMenuBar();
		RenderToolbar();

		const float bottom_height = std::clamp(ImGui::GetContentRegionAvail().y * 0.24f, 110.0f, 190.0f);
		const float main_height = std::max(180.0f, ImGui::GetContentRegionAvail().y - bottom_height - 4.0f);
		if (ImGui::BeginTable("##rsc_layout", 2,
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
		RenderDiagnosticsPanel(bottom_height);
		HandleShortcuts();
	}

private:
	// ------------------------------------------------------------ state
	RacChoice CurrentChoice() const {
		const auto choices = RacChoices();
		if (model_idx_ < 0 || static_cast<size_t>(model_idx_) >= choices.size())
			return choices.empty() ? RacChoice{} : choices.front();
		return choices[static_cast<size_t>(model_idx_)];
	}

	std::string SourcePath() const {
		if (working_dir_.empty()) return file_name_;
		const std::filesystem::path name(file_name_);
		if (name.is_absolute()) return name.string();
		return (std::filesystem::path(working_dir_) / name).string();
	}

	std::string Stem() const {
		std::string stem = std::filesystem::path(file_name_).stem().string();
		return stem.empty() ? std::string("program") : stem;
	}

	std::string OutputDirectory() const {
		std::string directory = m_emu ? m_emu->GetModelFilePath("wiz") : std::string();
		if (directory.empty()) directory = "wiz";
		std::error_code ec;
		std::filesystem::create_directories(directory, ec);
		return directory;
	}

	std::string RacCompiler() const {
		const RacChoice choice = CurrentChoice();
		std::string path = wiz::default_rac_path();
		const std::filesystem::path root = casioemu::wizui::RacRoot(path);
		if (!root.empty())
			path = (root / "rac.py").string();
		return path;
	}

	void MarkSaved() {
		saved_text_ = editor_.GetText();
		dirty_ = false;
	}

	void SyncDirty() {
		if (editor_.IsTextChanged())
			dirty_ = true;
	}

	bool DocumentModified() const {
		return dirty_ || saved_text_ != editor_.GetText();
	}

	void ClearResults() {
		built_ok_ = false;
		payload_.clear();
		launcher_.clear();
		payload_base_ = 0;
		launcher_base_ = 0;
		launcher_hex_.clear();
		listing_.clear();
		diags_.clear();
		editor_.SetErrorMarkers({});
		editor_.SetDiagnosticMarkers({});
	}

	void AddLog(Sev severity, const std::string& text) {
		log_.push_back({severity, text});
		if (severity == Sev::Error)
			casioemu::shell::AppendDiagnostic(casioemu::shell::LogSeverity::Error, text);
		else if (severity == Sev::Warning)
			casioemu::shell::AppendDiagnostic(casioemu::shell::LogSeverity::Warning, text);
		else
			casioemu::shell::AppendOutput(text);
	}

	void RefreshPalette() {
		const bool dark = ThemeManager::Instance().IsDarkMode();
		if (palette_ready_ && dark == palette_dark_)
			return;
		palette_dark_ = dark;
		palette_ready_ = true;
		editor_.SetPalette(dark ? TextEditor::GetDarkPalette() : TextEditor::GetLightPalette());
	}

	// ------------------------------------------------------------ build
	void DoBuild(bool run_after) {
		ClearResults();
		log_.clear();
		casioemu::shell::ClearBuildDiagnostics();
		const RacChoice choice = CurrentChoice();
		const std::string rac_path = RacCompiler();
		AddLog(Sev::Note, wiz::fmt("RAC model %s (%s), compiler %s", choice.dir.c_str(),
			choice.api_model.c_str(), rac_path.c_str()));

		if (!wiz::rac_available(rac_path)) {
			const std::string message = "RAC compiler not found at " + rac_path +
				". Set RAC_COMPILER to rac.py or run tools/fetch_rac.sh in the Wiz checkout.";
			AddLog(Sev::Error, message);
			diags_.push_back({Sev::Error, -1, -1, message});
			casioemu::shell::NotifyBuildFinished(false);
			return;
		}

		const std::string directory = OutputDirectory();
		rsc_path_ = (std::filesystem::path(directory) / (Stem() + ".rsc")).string();
		wiz::RacRopResult result;
		try {
			// Direct RSC mode: wiz passes this source to RAC verbatim.  Keep the
			// existing five-argument signature; a descriptor overload introduced
			// elsewhere needs no change here.
			result = wiz::build_rop_rac(editor_.GetText(), choice.api_model, "rsc",
				rsc_path_, rac_path);
		} catch (const std::exception& error) {
			AddLog(Sev::Error, error.what());
			diags_.push_back({Sev::Error, -1, -1, error.what()});
			casioemu::shell::NotifyBuildFinished(false);
			return;
		}
		if (!result.ok) {
			const std::string message = result.error.empty() ? "RAC build failed" : result.error;
			AddLog(Sev::Error, message);
			diags_.push_back({Sev::Error, -1, -1, message});
			AddLogRacLog(result.log);
			casioemu::shell::NotifyBuildFinished(false);
			return;
		}
		if (result.payload.empty()) {
			AddLog(Sev::Error, "RAC produced an empty payload");
			diags_.push_back({Sev::Error, -1, -1, "RAC produced an empty payload"});
			casioemu::shell::NotifyBuildFinished(false);
			return;
		}

		payload_ = result.payload;
		payload_base_ = result.payload_base;
		launcher_ = result.launcher;
		launcher_base_ = result.launcher_base;
		launcher_hex_ = HexBytes(launcher_);
		built_ok_ = true;

		AddLog(Sev::Note, wiz::fmt("payload %zu bytes @ %04X, launcher %zu bytes @ %04X",
			payload_.size(), payload_base_, launcher_.size(), launcher_base_));
		AddLog(Sev::Note, "launcher: " + launcher_hex_);
		AddLogRacLog(result.log);

		bin_path_ = (std::filesystem::path(directory) / (Stem() + ".bin")).string();
		asm_path_ = (std::filesystem::path(directory) / (Stem() + ".asm")).string();
		WriteFile(bin_path_, std::string(payload_.begin(), payload_.end()));
		listing_ = wiz::fmt("# RSC payload @ %04X (%zu bytes)\n# launcher @ %04X (%zu bytes)\n"
			"# launcher hex: %s\n# built by RAC from %s\n",
			payload_base_, payload_.size(), launcher_base_, launcher_.size(),
			launcher_hex_.c_str(), rsc_path_.c_str());
		if (!result.log.empty())
			listing_ += "\n# ---- RAC ----\n" + result.log;
		WriteFile(asm_path_, listing_);
		AddLog(Sev::Note, wiz::fmt("wrote %s, %s and %s", rsc_path_.c_str(),
			bin_path_.c_str(), asm_path_.c_str()));

		casioemu::shell::NotifyBuildFinished(true);
		if (run_after)
			InjectRop();
	}

	void AddLogRacLog(const std::string& rac_log) {
		if (rac_log.empty())
			return;
		for (const std::string& line : SplitLines(rac_log)) {
			if (line.empty())
				continue;
			const std::string lower = [&line] {
				std::string text;
				for (char c : line) text.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
				return text;
			}();
			const bool bad = lower.find("error") != std::string::npos ||
				lower.find("traceback") != std::string::npos;
			AddLog(bad ? Sev::Error : Sev::Note, line);
			if (bad)
				diags_.push_back({Sev::Error, -1, -1, line});
		}
	}

	void InjectRop() {
		if (!m_emu || !me_mmu || payload_.empty()) {
			AddLog(Sev::Error, "the debugger is not attached; build succeeded but nothing was injected");
			return;
		}
		const bool was_paused = m_emu->GetPaused();
		m_emu->SetPaused(true);
		for (uint32_t address = payload_base_; address < payload_base_ + 256; ++address)
			me_mmu->WriteData(address, 0, 0);
		for (uint32_t address = launcher_base_; address < launcher_base_ + 32; ++address)
			me_mmu->WriteData(address, 0, 0);

		auto write_block = [this](uint32_t base, const std::vector<uint8_t>& bytes,
			const char* what) {
			for (size_t i = 0; i < bytes.size(); ++i)
				me_mmu->WriteData(base + static_cast<uint32_t>(i), bytes[i], 0);
			for (size_t i = 0; i < bytes.size(); ++i) {
				if (me_mmu->ReadData(base + static_cast<uint32_t>(i), false) != bytes[i]) {
					AddLog(Sev::Error, wiz::fmt("%s write failed @ %04X+%zu (not RAM)", what, base, i));
					return false;
				}
			}
			AddLog(Sev::Note, wiz::fmt("%s verified @ %04X (%zu bytes)", what, base, bytes.size()));
			return true;
		};
		if (!write_block(payload_base_, payload_, "payload")) {
			m_emu->SetPaused(was_paused);
			return;
		}
		if (!write_block(launcher_base_, launcher_, "launcher")) {
			m_emu->SetPaused(was_paused);
			return;
		}
		// A launcher in the program input area is interpreted by the calculator's
		// EXE path, not executed as CPU code.  Only free-RAM launchers get a PC.
		const bool input_area = launcher_base_ == 0xD180 || launcher_base_ == 0x9268;
		if (input_area) {
			AddLog(Sev::Note, wiz::fmt("launcher staged in the input area @ %04X - press EXE (=)",
				launcher_base_));
		} else if (auto* cpu = m_emu->chipset.epscpu) {
			cpu->SetPC(launcher_base_ / 2);
			AddLog(Sev::Note, wiz::fmt("PC -> launcher @ %04X; running", launcher_base_));
		}
		m_emu->SetPaused(was_paused);
	}

	// ------------------------------------------------------------ lint
	void RunLint() {
		diags_.clear();
		TextEditor::ErrorMarkers markers;
		const std::string source = editor_.GetText();
		auto has_directive = [&source](const char* name) {
			return source.find(name) != std::string::npos;
		};
		auto report = [this, &markers](int line, Sev severity, const std::string& text) {
			diags_.push_back({severity, line, 1, text});
			if (line > 0) markers[line] = text;
		};
		int line = 0;
		int braces = 0;
		bool saw_main = false, saw_launcher = false;
		for (const std::string& text : SplitLines(source)) {
			++line;
			const size_t first = text.find_first_not_of(" \t");
			if (first == std::string::npos) continue;
			if (text.compare(first, 13, "@section.main") == 0) saw_main = true;
			if (text.compare(first, 17, "@section.launcher") == 0) saw_launcher = true;
			for (char c : text) {
				if (c == '{') ++braces;
				else if (c == '}') --braces;
			}
		}
		if (!saw_main) report(1, Sev::Error, "missing @section.main at <address> backup <address>");
		if (!saw_launcher) report(1, Sev::Warning, "missing @section.launcher - Build cannot produce a launcher");
		if (braces != 0) report(1, Sev::Warning, "unbalanced @build braces");
		if (!has_directive("lbl ")) report(1, Sev::Note, "no lbl labels found; RAC chains usually define at least one label");
		editor_.SetErrorMarkers(markers);
		const auto counts = casioemu::wizui::CountDiagnostics(diags_);
		AddLog(counts.errors ? Sev::Error : (counts.warnings ? Sev::Warning : Sev::Note),
			wiz::fmt("RSC lint: %d error(s), %d warning(s), %d note(s)", counts.errors,
				counts.warnings, counts.notes));
	}

	// ------------------------------------------------------------ files
	void SaveSource(bool save_as = false) {
		std::string path = SourcePath();
		if (save_as || working_dir_.empty()) {
			SystemDialogs::SaveFileDialog(file_name_, [this](std::filesystem::path chosen) {
				if (chosen.empty()) return;
				working_dir_ = chosen.parent_path().string();
				std::snprintf(file_name_, sizeof(file_name_), "%s",
					chosen.filename().string().c_str());
				const std::string target = chosen.string();
				if (WriteFile(target, editor_.GetText())) {
					MarkSaved();
					AddLog(Sev::Note, "saved " + target);
				} else {
					AddLog(Sev::Error, "cannot write " + target);
				}
			});
			return;
		}
		if (WriteFile(path, editor_.GetText())) {
			MarkSaved();
			AddLog(Sev::Note, "saved " + path);
		} else {
			AddLog(Sev::Error, "cannot write " + path);
		}
	}

	void LoadFile(const std::filesystem::path& path) {
		std::ifstream stream(path, std::ios::binary);
		if (!stream) {
			AddLog(Sev::Error, "cannot open " + path.string());
			return;
		}
		const std::string text{std::istreambuf_iterator<char>{stream},
			std::istreambuf_iterator<char>{}};
		if (!OpenEditorDocument(path.string(), text))
			AddLog(Sev::Warning, "this file has no @section directives; treated as RSC anyway");
		editor_.SetText(text);
		editor_.SetLanguageDefinition(MakeRscLanguage());
		MarkSaved();
	}

	void OpenFile() {
		SystemDialogs::OpenFileDialog([this](std::filesystem::path path) {
			if (!path.empty()) LoadFile(path);
		});
	}

	void NewProgram() {
		std::snprintf(file_name_, sizeof(file_name_), "%s", "program.rsc");
		working_dir_.clear();
		editor_.SetText(casioemu::wizui::kRscProgramTemplate);
		editor_.SetLanguageDefinition(MakeRscLanguage());
		MarkSaved();
		ClearResults();
		log_.clear();
		AddLog(Sev::Note, "new RSC program");
	}

	std::vector<std::filesystem::path> ExampleFiles() const {
		std::vector<std::filesystem::path> files;
		std::set<std::string> names;
		auto scan = [&files, &names](const std::filesystem::path& root) {
			std::error_code ec;
			if (!std::filesystem::is_directory(root, ec)) return;
			for (std::filesystem::recursive_directory_iterator it(root, ec), end;
				 !ec && it != end; it.increment(ec)) {
				if (!it->is_regular_file(ec) || it->path().extension() != ".rsc") continue;
				if (names.insert(it->path().filename().string()).second)
					files.push_back(it->path());
			}
		};
		scan(casioemu::wizui::RacRoot() / "rsc_ropchain");
		scan(WizExamplesDirectory());
		std::sort(files.begin(), files.end());
		return files;
	}

	void RenderExampleMenu() {
		const auto files = ExampleFiles();
		if (files.empty()) {
			ImGui::MenuItem("(no .rsc examples found)", nullptr, false, false);
			return;
		}
		for (const auto& file : files) {
			ImGui::PushID(file.string().c_str());
			const std::string label = file.stem().string() + "  (" +
				file.parent_path().filename().string() + ")";
			if (ImGui::MenuItem(label.c_str())) LoadFile(file);
			ImGui::PopID();
		}
	}

	// ------------------------------------------------------------ chrome
	static void ChooserLabel(const char* text) {
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(text);
		ImGui::SameLine();
	}

	void RenderMenuBar() {
		if (!ImGui::BeginMenuBar()) return;
		if (ImGui::BeginMenu("File")) {
			if (ImGui::MenuItem("New RSC program", "Ctrl+N")) NewProgram();
			if (ImGui::MenuItem("Open...", "Ctrl+O")) OpenFile();
			if (ImGui::MenuItem("Save", "Ctrl+S")) SaveSource();
			if (ImGui::MenuItem("Save As...")) SaveSource(true);
			if (ImGui::BeginMenu("Examples")) {
				RenderExampleMenu();
				ImGui::EndMenu();
			}
			ImGui::EndMenu();
		}
		if (ImGui::BeginMenu("Build")) {
			if (ImGui::MenuItem("Build", "F5")) DoBuild(false);
			if (ImGui::MenuItem("Build & Run", "Ctrl+F5")) DoBuild(true);
			if (ImGui::MenuItem("Inject chain", "Ctrl+I", false, !payload_.empty()))
				InjectRop();
			if (ImGui::MenuItem("Copy launcher", nullptr, false, !launcher_.empty()))
				CopyBuildLauncher();
			ImGui::Separator();
			if (ImGui::MenuItem("Lint RSC", "Ctrl+L")) RunLint();
			if (ImGui::MenuItem("Show RAC input")) PreprocessEditorDocument();
			ImGui::EndMenu();
		}
		if (ImGui::BeginMenu("View")) {
			ImGui::MenuItem("Log", nullptr, &log_tab_);
			ImGui::MenuItem("Chain preview", nullptr, &chain_tab_);
			ImGui::MenuItem("Gadget database", nullptr, &gadget_tab_);
			ImGui::EndMenu();
		}
		if (ImGui::BeginMenu("Help")) {
			ImGui::MenuItem("RAC syntax: tools/rac-compiler/docs/Syntax.md", nullptr, false, false);
			ImGui::MenuItem("Examples: tools/rac-compiler/rsc_ropchain", nullptr, false, false);
			ImGui::EndMenu();
		}
		ImGui::EndMenuBar();
	}

	void RenderToolbar() {
		const auto choices = RacChoices();
		ChooserLabel("RAC model");
		ImGui::SetNextItemWidth(220.0f);
		if (ImGui::BeginCombo("##rsc_model", CurrentChoice().label.c_str())) {
			for (size_t i = 0; i < choices.size(); ++i) {
				const bool selected = static_cast<int>(i) == model_idx_;
				if (ImGui::Selectable(choices[i].label.c_str(), selected))
					model_idx_ = static_cast<int>(i);
				if (selected) ImGui::SetItemDefaultFocus();
			}
			ImGui::EndCombo();
		}
		if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
			ImGui::BeginTooltip();
			ImGui::TextWrapped("%s", CurrentChoice().note.c_str());
			ImGui::TextDisabled("Launcher convention: %04X", CurrentChoice().launcher);
			ImGui::EndTooltip();
		}
		ImGui::SameLine();
		ImGui::TextDisabled("|");
		ImGui::SameLine();
		ChooserLabel("File");
		ImGui::SetNextItemWidth(190.0f);
		if (ImGui::InputText("##rsc_file", file_name_, sizeof(file_name_)))
			dirty_ = true;
		ImGui::SameLine();
		ImGui::TextDisabled("RSC");

		if (ImGui::GetCursorPosX() + 430.0f > ImGui::GetWindowContentRegionMax().x)
			ImGui::NewLine();

		ImGui::PushStyleColor(ImGuiCol_Button,
			built_ok_ ? ImVec4(0.15f, 0.55f, 0.15f, 1.0f) : ImVec4(0.55f, 0.12f, 0.12f, 1.0f));
		if (UIHelpers::ButtonWithShortcut("Build", "F5"))
			DoBuild(false);
		ImGui::PopStyleColor();
		ImGui::SameLine();
		if (UIHelpers::ButtonWithShortcut("Build & Run", "Ctrl+F5"))
			DoBuild(true);
		ImGui::SameLine();
		if (UIHelpers::ButtonWithShortcut("Inject", "Ctrl+I", ImVec2(70.0f, 0.0f)) && !payload_.empty())
			InjectRop();
		ImGui::SameLine();
		ImGui::TextDisabled("|");
		ImGui::SameLine();
		if (UIHelpers::ButtonWithShortcut("Lint", "Ctrl+L"))
			RunLint();
		ImGui::SameLine();
		if (UIHelpers::ButtonWithShortcut(DocumentModified() ? "Save*" : "Save", "Ctrl+S"))
			SaveSource();
		if (!launcher_hex_.empty()) {
			ImGui::SameLine();
			if (ImGui::Button("Copy launcher"))
				CopyBuildLauncher();
		}
		ImGui::TextDisabled("RAC: %s", RacCompiler().c_str());
	}

	void RenderSourcePanel(float height) {
		ImGui::BeginChild("##rsc_source_panel", ImVec2(-1, height), true);
		const float tab_height = ImGui::GetFrameHeight() + 6.0f;
		ImGui::BeginChild("##rsc_tabstrip", ImVec2(-1, tab_height), false,
			ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
		const std::string tab = wiz::fmt("%s%s", file_name_, DocumentModified() ? "*" : "");
		ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_FrameBg));
		ImGui::Button(tab.c_str(), ImVec2(std::min(260.0f, ImGui::CalcTextSize(tab.c_str()).x + 24.0f), 0.0f));
		ImGui::PopStyleColor();
		const std::string badge = wiz::fmt("RSC  |  %s  |  %s", CurrentChoice().label.c_str(),
			CurrentChoice().api_model.c_str());
		ImGui::SameLine();
		ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(),
			ImGui::GetWindowContentRegionMax().x - ImGui::CalcTextSize(badge.c_str()).x - 8.0f));
		ImGui::TextDisabled("%s", badge.c_str());
		ImGui::EndChild();
		ImGui::Separator();

		const float status_height = 2.0f * ImGui::GetTextLineHeightWithSpacing() + 4.0f;
		const float editor_height = std::max(80.0f, ImGui::GetContentRegionAvail().y - status_height);
		editor_.Render("##rsc_source", ImVec2(-1, editor_height), true);
		SyncDirty();
		const auto cursor = editor_.GetCursorPosition();
		ImGui::TextDisabled("Ln %d, Col %d   |   %d lines   |   RSC / RAC",
			cursor.mLine + 1, cursor.mColumn + 1, editor_.GetTotalLines());
		const char* state = built_ok_ ? "chain ready" : (payload_.empty() ? "not built" : "built");
		ImGui::TextDisabled("%s   |   %s   |   payload %zu bytes @ %04X",
			DocumentModified() ? "modified" : "saved", state, payload_.size(), payload_base_);
		ImGui::EndChild();
	}

	void RenderOutputPanel(float height) {
		ImGui::BeginChild("##rsc_output_panel", ImVec2(-1, height), true);
		if (ImGui::BeginTabBar("##rsc_output_tabs")) {
			if (ImGui::BeginTabItem("Log")) {
				ImGui::BeginChild("##rsc_log", ImVec2(-1, -1), false);
				if (ImGui::Button("Clear")) log_.clear();
				ImGui::SameLine();
				if (ImGui::Button("Copy")) {
					std::string text;
					for (const auto& item : log_)
						text += std::string(SevName(item.first)) + ": " + item.second + "\n";
					ImGui::SetClipboardText(text.c_str());
				}
				ImGui::Separator();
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
			if (ImGui::BeginTabItem("Chain")) {
				RenderChainTab();
				ImGui::EndTabItem();
			}
			if (ImGui::BeginTabItem("Gadgets")) {
				RenderGadgetsTab();
				ImGui::EndTabItem();
			}
			ImGui::EndTabBar();
		}
		ImGui::EndChild();
	}

	void RefreshGadgetData() {
		if (gadget_data_loaded_)
			return;
		gadget_data_loaded_ = true;
		gadgets_.clear();
		disassembly_.clear();
		const std::filesystem::path root = casioemu::wizui::RacRoot();
		if (root.empty())
			return;
		const std::filesystem::path dir = root / CurrentChoice().dir;
		std::error_code ec;
		if (!std::filesystem::is_directory(dir, ec))
			return;
		if (std::filesystem::is_regular_file(dir / "gadgets.txt", ec)) {
			std::ifstream in(dir / "gadgets.txt");
			std::string line;
			while (std::getline(in, line)) {
				if (line.empty() || line[0] == '#') continue;
				const size_t split = line.find_first_of(" \t");
				if (split == std::string::npos) continue;
				const std::string address = line.substr(0, split);
				char* end = nullptr;
				const unsigned long value = std::strtoul(address.c_str(), &end, 16);
				if (!end || *end) continue;
				std::string name = line.substr(line.find_first_not_of(" \t", split));
				if (name.empty()) continue;
				gadgets_[static_cast<uint32_t>(value)] = std::move(name);
			}
		}
		if (std::filesystem::is_regular_file(dir / "disas.txt", ec)) {
			std::ifstream in(dir / "disas.txt");
			std::string line;
			while (std::getline(in, line)) {
				const size_t semi = line.find(';');
				if (semi == std::string::npos) continue;
				const size_t bar = line.find('|', semi + 1);
				if (bar == std::string::npos) continue;
				const std::string address = line.substr(semi + 1, bar - semi - 1);
				char* end = nullptr;
				const unsigned long value = std::strtoul(address.c_str(), &end, 16);
				if (!end || *end) continue;
				std::string instruction = line.substr(0, semi);
				const size_t begin = instruction.find_first_not_of(" \t");
				if (begin == std::string::npos) continue;
				instruction = instruction.substr(begin);
				disassembly_[static_cast<uint32_t>(value)] = std::move(instruction);
			}
		}
	}

	void RenderChainTab() {
		if (payload_.empty()) {
			ImGui::TextDisabled("No RAC chain yet. Run Build (F5).");
			return;
		}
		ImGui::Text("Payload @ %04X (%zu bytes)", payload_base_, payload_.size());
		ImGui::Text("Launcher @ %04X (%zu bytes)", launcher_base_, launcher_.size());
		ImGui::SameLine();
		if (ImGui::SmallButton("Copy launcher")) CopyBuildLauncher();
		ImGui::Separator();
		ImGui::TextUnformatted("payload bytes");
		const std::string bytes = HexBytes(payload_, 16);
		ImGui::BeginChild("##rsc_payload_hex", ImVec2(-1, 150.0f), true);
		ImGui::TextWrapped("%s", bytes.c_str());
		ImGui::EndChild();
		ImGui::TextUnformatted("launcher");
		ImGui::TextWrapped("%s", launcher_hex_.c_str());
		ImGui::Separator();

		RefreshGadgetData();
		if (gadgets_.empty() && disassembly_.empty()) {
			ImGui::TextDisabled("No gadget / disassembly database found for %s under the RAC root.",
				CurrentChoice().dir.c_str());
			return;
		}
		ImGui::TextUnformatted("Gadget references (decoded from 16-bit chain words)");
		ImGui::BeginChild("##rsc_chain_refs", ImVec2(-1, -1), true);
		int shown = 0;
		for (size_t i = 0; i + 1 < payload_.size(); i += 2) {
			const uint32_t word_be = (static_cast<uint32_t>(payload_[i]) << 8) | payload_[i + 1];
			const uint32_t word_le = (static_cast<uint32_t>(payload_[i + 1]) << 8) | payload_[i];
			auto gadget = gadgets_.find(word_be);
			std::string decoded;
			if (gadget == gadgets_.end()) gadget = gadgets_.find(word_le);
			if (gadget != gadgets_.end()) decoded = gadget->second;
			auto instruction = disassembly_.find(word_be);
			if (instruction == disassembly_.end()) instruction = disassembly_.find(word_le);
			if (instruction != disassembly_.end()) {
				if (!decoded.empty()) decoded += "  |  ";
				decoded += instruction->second;
			}
			if (decoded.empty()) continue;
			ImGui::Text("%04X  %s", payload_base_ + static_cast<uint32_t>(i), decoded.c_str());
			if (++shown >= 300) {
				ImGui::TextDisabled("... more references omitted");
				break;
			}
		}
		if (!shown)
			ImGui::TextDisabled("No chain word matched a known gadget address.");
		ImGui::EndChild();
	}

	void RenderGadgetsTab() {
		RefreshGadgetData();
		if (gadgets_.empty()) {
			ImGui::TextDisabled("No gadgets.txt for %s under the RAC root.", CurrentChoice().dir.c_str());
			return;
		}
		ImGui::SetNextItemWidth(-1.0f);
		ImGui::InputTextWithHint("##rsc_gadget_filter", "Filter gadgets", gadget_filter_,
			sizeof(gadget_filter_));
		ImGui::TextDisabled("%zu gadgets", gadgets_.size());
		ImGui::BeginChild("##rsc_gadgets", ImVec2(-1, -1), true);
		int shown = 0;
		for (const auto& [address, name] : gadgets_) {
			if (gadget_filter_[0] &&
				name.find(gadget_filter_) == std::string::npos &&
				wiz::fmt("%05X", address).find(gadget_filter_) == std::string::npos)
				continue;
			ImGui::Text("%05X  %s", address, name.c_str());
			if (++shown >= 400) {
				ImGui::TextDisabled("... filtered list truncated");
				break;
			}
		}
		ImGui::EndChild();
	}

	void RenderDiagnosticsPanel(float height) {
		ImGui::BeginChild("##rsc_diag_panel", ImVec2(-1, height), true);
		ImGui::TextUnformatted("Diagnostics");
		ImGui::SameLine();
		if (ImGui::SmallButton("Lint now")) RunLint();
		ImGui::SameLine();
		if (ImGui::SmallButton("Clear")) {
			diags_.clear();
			editor_.SetErrorMarkers({});
			editor_.SetDiagnosticMarkers({});
		}
		ImGui::SameLine();
		const auto counts = casioemu::wizui::CountDiagnostics(diags_);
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
		ImGui::Separator();
		ImGui::BeginChild("##rsc_diag_list", ImVec2(-1, -1), false);
		if (diags_.empty())
			ImGui::TextColored(ImVec4(0.35f, 0.85f, 0.35f, 1.0f), "No diagnostics.");
		for (size_t i = 0; i < diags_.size(); ++i) {
			const SourceDiag& d = diags_[i];
			ImGui::PushID(static_cast<int>(i));
			ImGui::PushStyleColor(ImGuiCol_Text, DiagColor(d.sev));
			ImGui::TextUnformatted(SevName(d.sev));
			ImGui::PopStyleColor();
			ImGui::SameLine();
			if (d.line > 0 && ImGui::SmallButton(wiz::fmt("%s:%d", file_name_, d.line).c_str()))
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
		if (ImGui::IsKeyPressed(ImGuiKey_F5)) DoBuild(mod);
		if (mod && ImGui::IsKeyPressed(ImGuiKey_B)) DoBuild(false);
		if (mod && ImGui::IsKeyPressed(ImGuiKey_L)) RunLint();
		if (mod && ImGui::IsKeyPressed(ImGuiKey_S)) SaveSource();
		if (mod && ImGui::IsKeyPressed(ImGuiKey_O)) OpenFile();
		if (mod && ImGui::IsKeyPressed(ImGuiKey_N)) NewProgram();
		if (mod && ImGui::IsKeyPressed(ImGuiKey_I) && !payload_.empty()) InjectRop();
	}

	TextEditor editor_;
	bool palette_ready_ = false;
	bool palette_dark_ = false;
	int model_idx_ = 0;
	bool log_tab_ = true;
	bool chain_tab_ = false;
	bool gadget_tab_ = false;
	char file_name_[128] = "program.rsc";
	std::string working_dir_;
	std::string saved_text_;
	bool dirty_ = false;
	bool built_ok_ = false;
	std::vector<std::pair<Sev, std::string>> log_;
	std::vector<SourceDiag> diags_;
	std::vector<uint8_t> payload_;
	uint32_t payload_base_ = 0;
	std::vector<uint8_t> launcher_;
	uint32_t launcher_base_ = 0;
	std::string launcher_hex_;
	std::string bin_path_;
	std::string asm_path_;
	std::string rsc_path_;
	std::string listing_;
	std::unordered_map<uint32_t, std::string> gadgets_;
	std::unordered_map<uint32_t, std::string> disassembly_;
	bool gadget_data_loaded_ = false;
	char gadget_filter_[64]{};
};

} // namespace

UIWindow* CreateRscEditorWindow() {
	return new RscEditorWindow();
}
