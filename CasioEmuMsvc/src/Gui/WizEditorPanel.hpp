#pragma once
// Shared building blocks for the two toolchain IDE windows:
//
//   "Wiz Compiler" (WizToolchain.cpp) - .wz / .cwiz sources, plus the legacy
//                                        in-editor RSC mode, and
//   "RSC Compiler" (RscEditor.cpp)     - a dedicated .rsc / RAC IDE.
//
// Keeping the language definition, diagnostic palette and RAC model table here
// means both editors highlight RSC identically and both discover the same RAC
// compiler checkout.  Nothing here changes build output: the compilers are
// still called through the existing wiz:: APIs.

#include "Ui.hpp"
#include "imgui/TextEditor.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#if defined(__has_include)
#if __has_include("ModelCatalog.hpp")
#include "ModelCatalog.hpp"
#define CASIOEMU_WIZUI_HAS_MODEL_CATALOG 1
#endif
#endif

namespace casioemu::wizui {

// ---------------------------------------------------------------- diagnostics
enum class DiagSeverity { Error = 0, Warning = 1, Note = 2 };

struct SourceDiag {
	DiagSeverity sev = DiagSeverity::Error;
	int line = -1;
	int col = -1;
	std::string msg;
};

inline ImVec4 DiagColor(DiagSeverity severity) {
	const bool dark = ThemeManager::Instance().IsDarkMode();
	switch (severity) {
	case DiagSeverity::Error:
		return dark ? ImVec4(0.95f, 0.35f, 0.35f, 1.0f) : ImVec4(0.70f, 0.05f, 0.05f, 1.0f);
	case DiagSeverity::Warning:
		return dark ? ImVec4(0.95f, 0.80f, 0.20f, 1.0f) : ImVec4(0.60f, 0.38f, 0.00f, 1.0f);
	default:
		return dark ? ImVec4(0.45f, 0.75f, 0.95f, 1.0f) : ImVec4(0.05f, 0.35f, 0.65f, 1.0f);
	}
}

inline const char* DiagName(DiagSeverity severity) {
	switch (severity) {
	case DiagSeverity::Error:   return "error";
	case DiagSeverity::Warning: return "warning";
	default:                    return "note";
	}
}

struct DiagCounts {
	int errors = 0;
	int warnings = 0;
	int notes = 0;
};

inline DiagCounts CountDiagnostics(const std::vector<SourceDiag>& diags) {
	DiagCounts counts;
	for (const SourceDiag& item : diags) {
		if (item.sev == DiagSeverity::Error) ++counts.errors;
		else if (item.sev == DiagSeverity::Warning) ++counts.warnings;
		else ++counts.notes;
	}
	return counts;
}

// ------------------------------------------------------------------ source kind
enum class SourceKind { Wiz, Cwiz, Rsc };

inline SourceKind KindForPath(const std::string& path) {
	std::error_code ec;
	const std::string ext = std::filesystem::path(path).extension().string();
	if (ext == ".rsc") return SourceKind::Rsc;
	if (ext == ".wz") return SourceKind::Wiz;
	return SourceKind::Cwiz;
}

inline const char* KindLabel(SourceKind kind) {
	switch (kind) {
	case SourceKind::Wiz:  return "Wiz";
	case SourceKind::Rsc:  return "RSC / RAC";
	default:               return "CWiz";
	}
}

inline const char* KindExtension(SourceKind kind) {
	switch (kind) {
	case SourceKind::Wiz:  return ".wz";
	case SourceKind::Rsc:  return ".rsc";
	default:               return ".cwiz";
	}
}

// ----------------------------------------------------------------- RSC syntax
// Materially richer than the old 12-keyword definition.  The directive and
// gadget names come from tools/rac-compiler/docs/Syntax.md, Guide.md and the
// rsc_ropchain corpus, and are deliberately the exact spellings RAC accepts.
//
// TextEditor upper-cases identifiers when mCaseSensitive is false, so the
// keywords are stored upper-case (the old definition used lower-case and never
// matched anything).
inline TextEditor::LanguageDefinition MakeRscLanguage() {
	TextEditor::LanguageDefinition language;
	language.mName = "RSC / RAC";
	language.mCaseSensitive = false;
	language.mSingleLineComment = "#";
	language.mCommentStart = "/*";
	language.mCommentEnd = "*/";
	language.mPreprocChar = '@';
	language.mAutoIndentation = true;

	// Section / build directives and their arguments.
	for (const char* word : {
		"section", "set", "build", "at", "backup", "as", "org", "def",
		"var", "reg", "func", "return", "lbl", "hex", "adr", "eval",
		"call", "dist", "sizeof", "pr_length", "str",
		"emu.inj", "emu.inj_file", "emu.inj_var", "emu.inj_adr",
		"line.bytes", "line.gadgets", "output.file", "output.file_name"}) {
		language.mKeywords.insert(word);
	}
	// Convert to the upper-case form TextEditor looks up.  Doing it here rather
	// than writing the table in upper case keeps the source list readable.
	TextEditor::Keywords upper;
	for (const std::string& word : language.mKeywords) {
		std::string value;
		value.reserve(word.size());
		for (char c : word)
			value.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
		upper.insert(std::move(value));
	}
	language.mKeywords = std::move(upper);

	// Gadgets and symbols seen in the bundled RSC examples.  These are ordinary
	// identifiers in RAC (not reserved words), so they get KnownIdentifier
	// colouring rather than Keyword colouring.
	for (const char* word : {
		"main", "launcher", "backup", "start", "init", "restore", "text",
		"setlr", "setlr_pc", "setpc", "setsfr", "getkeycode", "getscancode",
		"ea_switchcase", "load_table", "calc_func", "render.ddd4", "line_print",
		"buffer_clear", "memcpy_auto_jump", "memzero", "clear", "brk", "di", "ei",
		"rt", "nop", "pop", "push", "sp", "ea", "call", "eval", "adr", "hex",
		"dist.main", "dist.backup", "dist.launcher"}) {
		language.mIdentifiers.emplace(word, TextEditor::Identifier{});
	}
	TextEditor::Identifiers known;
	for (const auto& [key, ident] : language.mIdentifiers) {
		std::string value;
		value.reserve(key.size());
		for (char c : key)
			value.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
		known.emplace(std::move(value), ident);
	}
	language.mIdentifiers = std::move(known);

	language.mTokenRegexStrings = {
		// @section.main at 0xd730 backup 0xe9e0 / @set.launcher1 / @build {...}
		{ "@[A-Za-z_.][A-Za-z0-9_.]*", TextEditor::PaletteIndex::Preprocessor },
		// str"HELLO", "quoted", 'token'
		{ "\\bstr\\s*\"([^\"\\\\]|\\\\.)*\"|\"([^\"\\\\]|\\\\.)*\"|'([^'\\\\]|\\\\.)*'", TextEditor::PaletteIndex::String },
		// Upper-case byte literals used by `hex FD 24` and 0x/deadicimal values.
		{ "\\b(0[xX][0-9a-fA-F]+|[0-9]+|[0-9A-F][0-9A-F])\\b", TextEditor::PaletteIndex::Number },
	};
	return language;
}

// New RSC program.  RAC itself does not have Wiz's `#for` / `#org` /
// `#launcher` directives - its equivalents are @section / org / @section.launcher
// - so the template carries both: the real RAC directives plus a comment that
// explains the mapping.  In particular the comment lines make the three
// requested directives discoverable and highlighted in the editor.
inline const char* kRscProgramTemplate =
	"# New RSC program for the RAC compiler.\n"
	"# Wiz equivalents: #for 580 selects the model, #org 0xd730 sets the origin,\n"
	"#                   #launcher 0xd180 stages the launcher (EXE to start).\n"
	"# RAC uses @section.<name> at <org> backup <backup>, `org`, and\n"
	"# @section.launcher at <address> instead.\n"
	"\n"
	"@section.main at 0xd730 backup 0xe9e0\n"
	"\n"
	"lbl main\n"
	"    setlr\n"
	"    setsfr\n"
	"    buffer_clear\n"
	"    xr0 = 0x30, 0x01, eval(adr(text) + dist.main)\n"
	"    line_print\n"
	"    render.ddd4\n"
	"    brk\n"
	"\n"
	"lbl text\n"
	"    str\"HELLO ROP\"\n"
	"    hex 00\n"
	"\n"
	"@section.launcher at 0xd180\n"
	"hex FD 24\n"
	"hex 30 30\n"
	"setlr\n"
	"xr0 = 0xd730, 0xe9e0\n"
	"call 09451\n"
	"hex fe 02\n"
	"er14 = 0xd72e\n"
	"sp = er14, pop er14\n";

// --------------------------------------------------------------- RAC model data
struct RacModel {
	const char* dir;      // directory under tools/rac-compiler
	const char* label;    // shown in the UI
	const char* api_model;// passed to wiz::build_rop_rac
	uint32_t launcher;    // conventional launcher address for this model
	const char* note;     // shown as a tooltip / status note
};

inline const std::vector<RacModel>& RacModels() {
	static const std::vector<RacModel> models = {
		{"580vnx",   "580  fx-580VN X",       "580",   0xD180, "primary 580 ROP target"},
		{"880btg",   "880  fx-880BTG",         "880",   0x9268, "880 gadget database; launcher staged in free RAM"},
		{"cy23d",    "CY-23D",                 "cy23d", 0xD180, "CY-23D gadget database (E9D4 scratch window)"},
		{"570vnp2",  "570  fx-570VN Plus II",  "580",   0xD180, "RAC database only; wiz backend currently uses 580"},
		{"991cnx_vf","991CN X (VF)",           "580",   0xD180, "RAC database only; wiz backend currently uses 580"},
	};
	return models;
}

// Locate the RAC checkout.  The running model's session directory is
// <model>/wiz, so its grandparent is the repository root that owns tools/.
inline std::filesystem::path RacRoot(const std::string& compiler_hint = {}) {
	std::error_code ec;
	auto usable = [&ec](const std::filesystem::path& root) {
		return !root.empty() && std::filesystem::is_regular_file(root / "rac.py", ec) && !ec;
	};
	if (!compiler_hint.empty()) {
		const std::filesystem::path hint = std::filesystem::path(compiler_hint).parent_path();
		if (usable(hint)) return hint;
	}
	for (const char* name : {"RAC_COMPILER", "CASIOEMU_RAC_DIR", "WIZ_ROOT"}) {
		if (const char* env = std::getenv(name)) {
			std::filesystem::path hint(env);
			if (hint.filename() == "rac.py") hint = hint.parent_path();
			if (usable(hint)) return hint;
		}
	}
#if defined(CASIOEMU_WIZUI_HAS_MODEL_CATALOG)
	{
		// Models() populates RacRoot() on the first scan.
		casioemu::shell::ModelCatalog::Instance().Models();
		const std::string& discovered = casioemu::shell::ModelCatalog::Instance().RacRoot();
		if (!discovered.empty()) {
			const std::filesystem::path root(discovered);
			if (usable(root)) return root;
		}
	}
#endif
	if (m_emu) {
		const std::filesystem::path session = m_emu->GetModelFilePath("wiz");
		const std::filesystem::path candidate =
			session.parent_path().parent_path().parent_path() / "tools" / "rac-compiler";
		if (usable(candidate)) return candidate;
	}
	return {};
}

inline std::string RacCompilerPath(const std::string& compiler_hint = {}) {
	const std::filesystem::path root = RacRoot(compiler_hint);
	if (!root.empty())
		return (root / "rac.py").lexically_normal().string();
	return "tools/rac-compiler/rac.py";
}

inline std::string HexBytes(const std::vector<uint8_t>& bytes, size_t per_line = 16) {
	std::string out;
	for (size_t i = 0; i < bytes.size(); ++i) {
		if (per_line && i && i % per_line == 0) out.push_back('\n');
		else if (i) out.push_back(' ');
		char buf[4];
		std::snprintf(buf, sizeof(buf), "%02X", bytes[i]);
		out += buf;
	}
	return out;
}

// ------------------------------------------------------------- model catalog
// Optional integration with casioemu::shell::ModelCatalog (owned by another
// agent).  When the header is absent the editors fall back to the hardcoded
// target list and their own RAC model table; nothing here edits the catalog.
struct CatalogEntry {
	std::string name;
	int hardware_id = -1;
	std::string hardware_target;
	std::string rop_model;
	bool rop_supported = false;
};

inline std::vector<CatalogEntry> CatalogModels() {
	std::vector<CatalogEntry> result;
#if defined(CASIOEMU_WIZUI_HAS_MODEL_CATALOG)
	for (const auto& entry : casioemu::shell::ModelCatalog::Instance().Models()) {
		CatalogEntry item;
		item.name = entry.displayName.empty() ? entry.key : entry.displayName;
		item.hardware_id = static_cast<int>(entry.hardwareId);
		item.hardware_target = entry.hardwareTarget;
		item.rop_model = entry.ropModel;
		item.rop_supported = entry.ropSupported;
		if (!item.name.empty()) result.push_back(std::move(item));
	}
#endif
	return result;
}

inline bool Is880Name(const std::string& name) {
	return name.find("880") != std::string::npos || name.find("cwii") != std::string::npos;
}

inline bool IsCwModelName(const std::string& name) {
	return name.find("580") != std::string::npos || name.find("570") != std::string::npos ||
		   name.find("991") != std::string::npos || name.find("cw") != std::string::npos ||
		   name.find("CY-23D") != std::string::npos;
}

} // namespace casioemu::wizui
