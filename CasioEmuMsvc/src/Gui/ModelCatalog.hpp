#pragma once

// ---------------------------------------------------------------------------
// ModelCatalog - the data-driven inventory of calculator models.
//
// The shell used to enumerate only the directories in its "models" folder and
// hardcode a few labels.  This catalog is the single source of truth for both
// the emulator and the bundled CWiz/CWX ROP toolchain.  It discovers models
// from two independent sources and merges them into one deterministic list:
//
//   (a) installed emulator model directories - config.bin / config.json /
//       interface.png / rom.bin, parsed with casioemu::LoadModelInfoFromFolder.
//       Model names, hardware ids and ROM paths come from the model config;
//       no per-model address table lives here.
//
//   (b) RAC / CWiz ROP model directories - <rac root>/<model>/config.json with
//       gadgets.txt and labels.txt.  The RAC root is discovered from the
//       environment (CASIOEMU_RAC_DIR, WIZ_ROOT, RAC_COMPILER), from ancestors
//       of the models folder and the executable, and optionally from the
//       compiler's rop_model.hpp registry when that header is available.
//       Optional top-level metadata keys (hardware_id, hardware_target,
//       target, core, emulator_model, display_name, rom_path) are honoured;
//       otherwise a ROP model is paired with an emulator model by comparing
//       normalised names (so "fx-580VN X" pairs with "580vnx", "CY-23D" with
//       "cy23d", and a ROP-only directory stays visible as ROP-only).
//
// Public API (all methods are GUI-thread only; the singleton caches its scan):
//
//   ModelCatalog::Instance()                   the process-wide singleton
//   .Refresh(modelsRoot = {})                  rescan; returns Models()
//   .Models()                                  const vector<CatalogEntry>&,
//                                              sorted deterministically
//   .Invalidate()                              drop the cache (after import)
//   .FindByRomPath(path)                       entry that owns a ROM (or dir)
//   .FindByModelDir(path)                      entry for an emulator folder
//   .FindByRopModel(name)                      entry for a RAC model dir; also
//                                              accepts legacy "580"/"880"
//   .FindByHardwareTarget(name)                first entry for "cw"/"cwii"/...
//   .ResolveHardwareTarget(nameOrRopModel)     compiler target for a selection
//   .RacRoot()                                 discovered RAC root (may be "")
//   .LastError()                               non-fatal discovery diagnostics
//
// WizToolchain can replace its hardcoded
//   const std::string model = HardwareTarget() == "cwii" ? "880" : "580";
// with a lookup such as
//   const auto* entry = ModelCatalog::Instance().FindByHardwareTarget(target);
//   const std::string model = entry ? entry->ropModel : std::string();
// and use entry->hardwareTarget / entry->displayName for the log and UI.
// ---------------------------------------------------------------------------

#include <filesystem>
#include <string>
#include <vector>

namespace casioemu::shell {

enum class ModelSource {
	None = 0,
	Emulator = 1,  // installed emulator model directory
	Rop = 2,       // RAC/CWiz ROP model directory
	Both = 3,      // the two above were matched into one model
};

struct CatalogEntry {
	// Stable identity: the emulator folder name, or the RAC dir name when the
	// model is ROP-only.
	std::string key;
	std::string displayName;

	// Emulator side (empty when the model is ROP-only).
	std::string modelDir;
	std::string romPath;
	unsigned short hardwareId = 0;  // casioemu::HardwareId; 0 = unknown
	std::string hardwareName;       // "CWX", "CWII", "CG100", ...
	std::string hardwareTarget;     // compiler target: "cw", "cwii", "cy23d", ...
	std::string coreName;           // "U16", "U8", "CG100", ... (short badge)
	bool openable = false;          // config loaded AND ROM present
	bool broken = false;            // model dir exists but config is unreadable

	// ROP side (empty when no RAC model matches this emulator model).
	std::string ropModel;        // RAC directory name, e.g. "580vnx"
	bool ropSupported = false;   // config.json + gadgets.txt + labels.txt
	std::string ropModelDir;

	ModelSource source = ModelSource::None;
	std::string metadataSource;  // "config.bin", "config.json", "rac:config.json"
	std::string error;           // why the entry cannot be opened (if any)
};

class ModelCatalog {
public:
	static ModelCatalog& Instance();

	// Rescan the models folder and every discovered RAC root.  Safe to call
	// repeatedly; the result is cached until Invalidate() or a new root.
	const std::vector<CatalogEntry>& Refresh(const std::filesystem::path& modelsRoot = {});
	const std::vector<CatalogEntry>& Models();
	void Invalidate();

	const CatalogEntry* FindByRomPath(const std::string& path) const;
	const CatalogEntry* FindByModelDir(const std::string& path) const;
	const CatalogEntry* FindByRopModel(const std::string& name) const;
	const CatalogEntry* FindByHardwareTarget(const std::string& target) const;
	// Accepts a compiler target, a RAC model name, or the legacy "580"/"880".
	// Returns an empty string when nothing in the catalog matches.
	std::string ResolveHardwareTarget(const std::string& nameOrRopModel) const;

	const std::string& RacRoot() const { return racRoot_; }
	const std::string& LastError() const { return error_; }

	ModelCatalog(const ModelCatalog&) = delete;
	ModelCatalog& operator=(const ModelCatalog&) = delete;

private:
	ModelCatalog() = default;
	~ModelCatalog() = default;

	std::vector<CatalogEntry> entries_;
	std::filesystem::path modelsRoot_;
	std::string racRoot_;
	std::string error_;
	bool loaded_ = false;
};

// Human-readable source tag for tooltips / diagnostics.
const char* ModelSourceLabel(ModelSource source);
// "CWX / U16" style label used by the chooser rows.
std::string ModelHardwareLabel(const CatalogEntry& entry);

} // namespace casioemu::shell
