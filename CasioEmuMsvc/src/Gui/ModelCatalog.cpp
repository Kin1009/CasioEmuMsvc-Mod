#include "Gui/ModelCatalog.hpp"

#include "ModelConfig.h"

// The compiler is an optional dependency.  When its snapshot is present we
// reuse its RAC path helper and target aliases; the catalog still works with
// an older snapshot (or with no compiler at all) via filesystem discovery.
#if __has_include("rop.hpp")
#include "rop.hpp"
#define CASIOEMU_MODEL_CATALOG_HAS_WIZ_ROP 1
#endif
#if __has_include("targets.hpp")
#include "targets.hpp"
#define CASIOEMU_MODEL_CATALOG_HAS_WIZ_TARGETS 1
#endif
#if __has_include("rop_model.hpp")
#include "rop_model.hpp"
#define CASIOEMU_MODEL_CATALOG_HAS_ROP_MODEL_REGISTRY 1
#endif

#include <SDL.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <utility>

namespace casioemu::shell {
namespace {

namespace fs = std::filesystem;

#ifdef CASIOEMU_MODEL_CATALOG_HAS_ROP_MODEL_REGISTRY
// The generic registry exposes rac_root(); add whatever root it discovers so
// the catalog and the compiler agree on model availability.  No per-model
// data lives in this file.
inline fs::path ProbeRegistryRoot() {
	const std::string root = wiz::rop_model::rac_root();
	return root.empty() ? fs::path() : fs::path(root);
}
#endif

std::string Lower(std::string text) {
	for (char& ch : text)
		ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
	return text;
}

// Name comparison key: "fx-580VN X" -> "580vnx", "991CN X VF" -> "991cnxvf".
std::string NormalizeName(const std::string& text) {
	std::string out;
	for (char ch : Lower(text)) {
		if (std::isalnum(static_cast<unsigned char>(ch)))
			out.push_back(ch);
	}
	return out;
}

bool SamePath(const std::string& left, const std::string& right) {
	if (left.empty() || right.empty())
		return false;
	if (left == right)
		return true;
	std::error_code ec;
	const fs::path a = fs::weakly_canonical(fs::path(left), ec);
	if (ec)
		return false;
	const fs::path b = fs::weakly_canonical(fs::path(right), ec);
	if (ec)
		return false;
	return a == b;
}

bool IsDirectory(const fs::path& path) {
	std::error_code ec;
	return fs::is_directory(path, ec) && !ec;
}

bool IsFile(const fs::path& path) {
	std::error_code ec;
	return fs::is_regular_file(path, ec) && !ec;
}

fs::path ResolveRomPath(const fs::path& model_dir, const std::string& rom_path) {
	if (rom_path.empty())
		return {};
	fs::path candidate(rom_path);
	if (!candidate.is_absolute())
		candidate = model_dir / candidate;
	std::error_code ec;
	return fs::weakly_canonical(candidate, ec);
}

// Top-level scalar fields of a RAC config.json.  The nested char_to_hex /
// token_to_hex maps also use quoted values, so depth tracking is important:
// only depth 1 (direct children of the root object) is considered.  This is
// deliberately tiny - the catalog needs a few metadata keys, not a JSON DOM.
struct RacMetadata {
	std::map<std::string, std::string> strings;
	std::map<std::string, long long> numbers;
};

RacMetadata ReadRacMetadata(const fs::path& path) {
	RacMetadata result;
	std::ifstream stream(path);
	if (!stream)
		return result;
	std::string line;
	int depth = 0;
	bool in_string = false;
	bool escaped = false;
	while (std::getline(stream, line)) {
		// Key/value pair on this line, accepted only at the top level.
		if (depth == 1) {
			size_t pos = line.find_first_not_of(" \t\r");
			if (pos != std::string::npos && line[pos] == '"') {
				const size_t key_end = line.find('"', pos + 1);
				if (key_end != std::string::npos) {
					const std::string key = line.substr(pos + 1, key_end - pos - 1);
					size_t colon = line.find(':', key_end + 1);
					if (colon != std::string::npos) {
						size_t value_start = line.find_first_not_of(" \t", colon + 1);
						if (value_start != std::string::npos) {
							std::string raw;
							if (line[value_start] == '"') {
								const size_t value_end = line.find('"', value_start + 1);
								if (value_end != std::string::npos)
									raw = line.substr(value_start + 1, value_end - value_start - 1);
							}
							else {
								const size_t value_end = line.find_first_of(",} \t\r", value_start);
								raw = line.substr(value_start, value_end == std::string::npos
									? std::string::npos : value_end - value_start);
							}
							if (line[value_start] == '"')
								result.strings[key] = std::move(raw);
							else {
								try {
									result.numbers[key] = std::stoll(raw);
								}
								catch (...) {
								}
							}
						}
					}
				}
			}
		}
		// Update brace depth after reading the line's pair.
		for (char ch : line) {
			if (escaped) {
				escaped = false;
				continue;
			}
			if (ch == '\\' && in_string) {
				escaped = true;
				continue;
			}
			if (ch == '"') {
				in_string = !in_string;
				continue;
			}
			if (in_string)
				continue;
			if (ch == '{')
				++depth;
			else if (ch == '}')
				--depth;
		}
	}
	return result;
}

const std::string& FirstString(const RacMetadata& meta,
		std::initializer_list<const char*> keys) {
	static const std::string empty;
	for (const char* key : keys) {
		const auto it = meta.strings.find(key);
		if (it != meta.strings.end() && !it->second.empty())
			return it->second;
	}
	return empty;
}

// Hardware-class -> compiler target mapping.  This is a *class* mapping (not
// a per-model address table): every CWX model compiles as "cw", every CWII
// model as "cwii".  New classes get an empty target until the compiler names
// one, or a model config declares its own `hardware_target` / `wiz_target`.
std::string HardwareTargetForId(unsigned short id) {
	switch (id) {
	case casioemu::HW_CLASSWIZ:
		return "cw";
	case casioemu::HW_CLASSWIZ_II:
		return "cwii";
	default:
		return {};
	}
}

std::string CoreNameForId(unsigned short id, bool u16_mode) {
	switch (id) {
	case casioemu::HW_CLASSWIZ:
		return "U16";
	case casioemu::HW_CLASSWIZ_II:
		return "U8";
	case casioemu::HW_ARCH:
		return "CG100";
	default:
		return u16_mode ? "U16" : "U8";
	}
}

std::string CanonicalTarget(const std::string& text) {
	if (text.empty())
		return {};
#ifdef CASIOEMU_MODEL_CATALOG_HAS_WIZ_TARGETS
	try {
		if (const auto canonical = wiz::canonical(text))
			return *canonical;
	}
	catch (...) {
	}
#endif
	return Lower(text);
}

void AddRootCandidate(const fs::path& candidate, std::vector<fs::path>& roots,
		std::map<std::string, fs::path>& seen) {
	if (candidate.empty())
		return;
	std::error_code ec;
	const fs::path root = fs::weakly_canonical(candidate, ec);
	if (ec || !IsDirectory(root))
		return;
	const std::string key = root.string();
	if (seen.emplace(key, root).second)
		roots.push_back(root);
}

void AddAncestorRoots(const fs::path& start, std::vector<fs::path>& roots,
		std::map<std::string, fs::path>& seen) {
	std::error_code ec;
	fs::path path = fs::weakly_canonical(start, ec);
	if (ec)
		path = start.lexically_normal();
	for (int level = 0; level <= 4 && !path.empty(); ++level) {
		AddRootCandidate(path / "tools" / "rac-compiler", roots, seen);
		AddRootCandidate(path / "Wiz" / "tools" / "rac-compiler", roots, seen);
		AddRootCandidate(path / "Resources" / "wiz" / "tools" / "rac-compiler", roots, seen);
		AddRootCandidate(path / "wiz" / "tools" / "rac-compiler", roots, seen);
		const fs::path parent = path.parent_path();
		if (parent == path)
			break;
		path = parent;
	}
}

// Only used by callers that ask for Models() without naming a folder first.
// The shell always passes its own ModelsDirectory(), so this is a fallback for
// tools and tests that use the public catalog API directly.
fs::path DefaultModelsRoot() {
	if (const char* value = std::getenv("CASIOEMU_MODELS_DIR"); value && *value)
		return fs::path(value);
	std::error_code ec;
	const fs::path cwd = fs::current_path(ec);
	if (!ec) {
		const fs::path local = cwd / "models";
		if (IsDirectory(local))
			return local;
	}
	if (const char* base = SDL_GetBasePath()) {
		const fs::path executable(base);
		for (const fs::path candidate : {
				executable / "models",
				executable / ".." / "models",
				executable / ".." / "Resources" / "models"}) {
			if (IsDirectory(candidate)) {
				std::error_code canon_ec;
				return fs::weakly_canonical(candidate, canon_ec);
			}
		}
	}
	if (const char* home = std::getenv("HOME"); home && *home) {
		const fs::path candidate = fs::path(home) / "models";
		if (IsDirectory(candidate))
			return candidate;
	}
	return {};
}

std::vector<fs::path> RacRoots(const fs::path& models_root) {
	std::vector<fs::path> roots;
	std::map<std::string, fs::path> seen;
	for (const char* name : {"CASIOEMU_RAC_DIR", "WIZ_RAC_DIR"}) {
		if (const char* value = std::getenv(name); value && *value)
			AddRootCandidate(fs::path(value), roots, seen);
	}
	if (const char* rac = std::getenv("RAC_COMPILER"); rac && *rac)
		AddRootCandidate(fs::path(rac).parent_path(), roots, seen);
	if (const char* wiz = std::getenv("WIZ_ROOT"); wiz && *wiz)
		AddRootCandidate(fs::path(wiz) / "tools" / "rac-compiler", roots, seen);
#ifdef CASIOEMU_MODEL_CATALOG_HAS_WIZ_ROP
	// Reuse the compiler's own lookup when this snapshot provides it.
	const std::string compiler_rac = wiz::default_rac_path();
	if (!compiler_rac.empty())
		AddRootCandidate(fs::path(compiler_rac).parent_path(), roots, seen);
#endif
#ifdef CASIOEMU_MODEL_CATALOG_HAS_ROP_MODEL_REGISTRY
	AddRootCandidate(ProbeRegistryRoot(), roots, seen);
#endif
	if (!models_root.empty())
		AddAncestorRoots(models_root, roots, seen);
	std::error_code ec;
	const fs::path cwd = fs::current_path(ec);
	if (!ec)
		AddAncestorRoots(cwd, roots, seen);
	if (const char* base = SDL_GetBasePath()) {
		const fs::path executable(base);
		AddAncestorRoots(executable, roots, seen);
		AddRootCandidate(executable / ".." / "Resources" / "wiz" / "tools" /
			"rac-compiler", roots, seen);
	}
#ifdef CASIOEMU_WIZ_DATA_DIR
	AddAncestorRoots(fs::path(CASIOEMU_WIZ_DATA_DIR), roots, seen);
#endif
	return roots;
}

// Merge score for pairing an emulator model with a RAC model directory.
// Explicit metadata wins; then exact normalised names; then the RAC name as a
// suffix of the emulator name ("fx-580VN X" / "580vnx"); then a substring.
int RopMatchScore(const std::string& emulator_key, const std::string& emulator_name,
		const std::string& explicit_model, const std::string& rop_name) {
	const std::string e_key = NormalizeName(emulator_key);
	const std::string e_name = NormalizeName(emulator_name);
	const std::string e_meta = NormalizeName(explicit_model);
	const std::string r_name = NormalizeName(rop_name);
	if (r_name.empty())
		return 0;
	if (!e_meta.empty() && (e_meta == r_name || e_meta == e_key || e_meta == e_name))
		return 4;
	if (!e_meta.empty() && (e_meta.find(r_name) != std::string::npos ||
			r_name.find(e_meta) != std::string::npos))
		return 3;
	if (r_name == e_key || r_name == e_name)
		return 3;
	if (!e_key.empty() && e_key.size() > r_name.size() &&
			e_key.compare(e_key.size() - r_name.size(), r_name.size(), r_name) == 0)
		return 2;
	if (!e_name.empty() && e_name.size() > r_name.size() &&
			e_name.compare(e_name.size() - r_name.size(), r_name.size(), r_name) == 0)
		return 2;
	if ((!e_key.empty() && e_key.find(r_name) != std::string::npos) ||
			(!e_name.empty() && e_name.find(r_name) != std::string::npos))
		return 1;
	return 0;
}

struct RopDiscovery {
	CatalogEntry entry;
	std::string emulatorModel;     // optional explicit pairing hint
	long long initialSp = 0;       // RAC config.json overflow_initial_sp
};

std::vector<CatalogEntry> ScanEmulatorModels(const fs::path& root, std::string& error) {
	std::vector<CatalogEntry> result;
	if (root.empty()) {
		error = "Choose a models folder.";
		return result;
	}
	std::error_code ec;
	if (!IsDirectory(root)) {
		error = "Choose a models folder.";
		return result;
	}
	for (const auto& item : fs::directory_iterator(root,
			fs::directory_options::skip_permission_denied, ec)) {
		if (ec) {
			if (error.empty())
				error = "Cannot read the models folder: " + ec.message();
			break;
		}
		std::error_code item_ec;
		if (!item.is_directory(item_ec))
			continue;
		const std::string folder = item.path().filename().string();
		if (folder.empty() || folder == ".online" || folder.front() == '.')
			continue;

		CatalogEntry entry;
		entry.key = folder;
		entry.displayName = folder;
		entry.modelDir = item.path().string();
		entry.source = ModelSource::Emulator;
		entry.metadataSource = "folder";

		casioemu::ModelInfo info{};
		std::string loaded_from;
		std::string load_error;
		if (LoadModelInfoFromFolder(item.path(), info, &loaded_from, &load_error)) {
			if (!info.model_name.empty())
				entry.displayName = info.model_name;
			entry.hardwareId = info.hardware_id;
			entry.hardwareName = casioemu::HardwareDisplayName(info.hardware_id);
			entry.hardwareTarget = HardwareTargetForId(info.hardware_id);
			entry.coreName = CoreNameForId(info.hardware_id, info.u16_mode);
			entry.metadataSource = loaded_from.empty() ? "config" : loaded_from;
			fs::path rom = ResolveRomPath(item.path(), info.rom_path);
			if (!IsFile(rom)) {
				rom = item.path() / "rom.bin";
				if (!IsFile(rom))
					rom.clear();
			}
			entry.romPath = rom.string();
			entry.openable = !entry.romPath.empty();
			if (!entry.openable)
				entry.error = "ROM is missing.";
			// Model authors can declare these in config.json's `extra` map.
			for (const char* key : {"hardware_target", "wiz_target", "rop_model"}) {
				const auto it = info.extra.find(key);
				if (it != info.extra.end() && !it->second.empty()) {
					if (std::strcmp(key, "rop_model") == 0)
						entry.hardwareTarget = entry.hardwareTarget.empty()
							? it->second : entry.hardwareTarget;
					else
						entry.hardwareTarget = CanonicalTarget(it->second);
				}
			}
		}
		else {
			entry.broken = true;
			entry.error = load_error.empty() ? "Model config is unreadable." : load_error;
		}
		result.push_back(std::move(entry));
	}
	std::sort(result.begin(), result.end(), [](const CatalogEntry& a, const CatalogEntry& b) {
		const std::string a_name = NormalizeName(a.displayName);
		const std::string b_name = NormalizeName(b.displayName);
		if (a_name != b_name)
			return a_name < b_name;
		return a.key < b.key;
	});
	return result;
}

std::vector<RopDiscovery> ScanRopModels(const std::vector<fs::path>& roots, std::string& error) {
	std::vector<RopDiscovery> result;
	std::map<std::string, fs::path> seen;
	for (const fs::path& root : roots) {
		std::error_code ec;
		for (const auto& item : fs::directory_iterator(root,
				fs::directory_options::skip_permission_denied, ec)) {
			if (ec) {
				if (error.empty())
					error = "Cannot read ROP models folder: " + ec.message();
				break;
			}
			std::error_code item_ec;
			if (!item.is_directory(item_ec))
				continue;
			const fs::path config = item.path() / "config.json";
			if (!IsFile(config))
				continue;
			const std::string folder = item.path().filename().string();
			if (folder.empty() || folder.front() == '.')
				continue;
			std::error_code canon_ec;
			const fs::path canonical = fs::weakly_canonical(item.path(), canon_ec);
			const std::string dedupe = canon_ec ? item.path().string() : canonical.string();
			if (!seen.emplace(folder, dedupe).second)
				continue;

			CatalogEntry entry;
			entry.key = folder;
			entry.displayName = folder;
			entry.ropModel = folder;
			entry.ropModelDir = dedupe;
			entry.source = ModelSource::Rop;
			entry.metadataSource = "rac:config.json";

			const RacMetadata meta = ReadRacMetadata(config);
			const std::string label = FirstString(meta,
				{"display_name", "model_name", "name", "displayName"});
			if (!label.empty())
				entry.displayName = label;
			entry.hardwareName = FirstString(meta, {"hardware", "hardware_name"});
			const std::string target = FirstString(meta,
				{"hardware_target", "target", "compiler_target"});
			if (!target.empty())
				entry.hardwareTarget = CanonicalTarget(target);
			const std::string core = FirstString(meta, {"core"});
			if (!core.empty())
				entry.coreName = core;
			const auto hardware_it = meta.numbers.find("hardware_id");
			if (hardware_it != meta.numbers.end()) {
				entry.hardwareId = static_cast<unsigned short>(hardware_it->second);
				if (entry.hardwareName.empty())
					entry.hardwareName = casioemu::HardwareDisplayName(entry.hardwareId);
				if (entry.hardwareTarget.empty())
					entry.hardwareTarget = HardwareTargetForId(entry.hardwareId);
				if (entry.coreName.empty())
					entry.coreName = CoreNameForId(entry.hardwareId, false);
			}
			const std::string rom = FirstString(meta, {"rom_path"});
			if (!rom.empty()) {
				fs::path rom_path(rom);
				if (!rom_path.is_absolute())
					rom_path = item.path() / rom_path;
				std::error_code rom_ec;
				rom_path = fs::weakly_canonical(rom_path, rom_ec);
				if (!rom_ec && IsFile(rom_path))
					entry.romPath = rom_path.string();
			}

			// A ROP model is usable when RAC has both its gadget table and its
			// label table; config.json alone is not enough to build a chain.
			entry.ropSupported = IsFile(item.path() / "gadgets.txt") &&
				IsFile(item.path() / "labels.txt");

			RopDiscovery discovery;
			discovery.entry = std::move(entry);
			discovery.emulatorModel = FirstString(meta,
				{"emulator_model", "emulator", "model_dir"});
			const auto sp_it = meta.numbers.find("overflow_initial_sp");
			if (sp_it != meta.numbers.end())
				discovery.initialSp = sp_it->second;
			result.push_back(std::move(discovery));
		}
	}
	std::sort(result.begin(), result.end(), [](const RopDiscovery& a, const RopDiscovery& b) {
		return a.entry.key < b.entry.key;
	});
	return result;
}

} // namespace

const char* ModelSourceLabel(ModelSource source) {
	switch (source) {
	case ModelSource::Emulator:
		return "Emulator model";
	case ModelSource::Rop:
		return "ROP target only";
	case ModelSource::Both:
		return "Emulator + ROP";
	default:
		return "Unknown";
	}
}

std::string ModelHardwareLabel(const CatalogEntry& entry) {
	if (entry.hardwareName.empty() && entry.coreName.empty())
		return {};
	if (entry.hardwareName.empty())
		return entry.coreName;
	if (entry.coreName.empty())
		return entry.hardwareName;
	return entry.hardwareName + " / " + entry.coreName;
}

ModelCatalog& ModelCatalog::Instance() {
	static ModelCatalog instance;
	return instance;
}

void ModelCatalog::Invalidate() {
	loaded_ = false;
	entries_.clear();
	modelsRoot_.clear();
	racRoot_.clear();
	error_.clear();
}

const std::vector<CatalogEntry>& ModelCatalog::Refresh(const fs::path& models_root) {
	fs::path root = models_root;
	if (root.empty())
		root = modelsRoot_.empty() ? DefaultModelsRoot() : modelsRoot_;
	Invalidate();
	modelsRoot_ = root;

	auto emulator = ScanEmulatorModels(root, error_);
	const auto roots = RacRoots(root);
	for (const fs::path& rac : roots) {
		if (!racRoot_.empty())
			break;
		racRoot_ = rac.string();
	}
	auto rops = ScanRopModels(roots, error_);

	// Pair each emulator model with the best unused RAC model directory.
	std::map<std::string, size_t> used_rop;
	for (CatalogEntry& emu : emulator) {
		size_t best_index = rops.size();
		int best_score = 0;
		for (size_t index = 0; index < rops.size(); ++index) {
			if (used_rop.count(rops[index].entry.key))
				continue;
			const int score = RopMatchScore(emu.key, emu.displayName,
				rops[index].emulatorModel, rops[index].entry.ropModel);
			if (score > best_score) {
				best_score = score;
				best_index = index;
			}
		}
		if (best_index == rops.size())
			continue;
		RopDiscovery& rop = rops[best_index];
		used_rop[rop.entry.key] = best_index;
		emu.ropModel = rop.entry.ropModel;
		emu.ropModelDir = rop.entry.ropModelDir;
		emu.ropSupported = rop.entry.ropSupported;
		if (emu.hardwareTarget.empty())
			emu.hardwareTarget = rop.entry.hardwareTarget;
		if (emu.coreName.empty())
			emu.coreName = rop.entry.coreName;
		if (emu.hardwareId == 0)
			emu.hardwareId = rop.entry.hardwareId;
		emu.source = ModelSource::Both;
	}

	// ROP-only directories often have no emulator pack at all.  RAC already
	// records the initial stack pointer per firmware family in config.json;
	// reuse it as a generic hardware hint when that family is also represented
	// by a paired model (e.g. 991cnx_vf and 570vnp2 share the fx-580VN X
	// overflow_initial_sp).  No address table is added: the value is read from
	// the RAC metadata that ships with each model.
	std::map<long long, const CatalogEntry*> hardware_by_sp;
	for (const CatalogEntry& emu : emulator) {
		if (emu.ropModel.empty())
			continue;
		for (const RopDiscovery& rop : rops) {
			if (rop.entry.ropModel == emu.ropModel) {
				if (rop.initialSp != 0)
					hardware_by_sp.emplace(rop.initialSp, &emu);
				break;
			}
		}
	}
	for (RopDiscovery& rop : rops) {
		if (used_rop.count(rop.entry.key) || rop.entry.hardwareId != 0 ||
				!rop.entry.hardwareTarget.empty())
			continue;
		const auto it = hardware_by_sp.find(rop.initialSp);
		if (it == hardware_by_sp.end() || it->second == nullptr)
			continue;
		rop.entry.hardwareId = it->second->hardwareId;
		rop.entry.hardwareName = it->second->hardwareName;
		rop.entry.hardwareTarget = it->second->hardwareTarget;
		rop.entry.coreName = it->second->coreName;
	}

	entries_ = std::move(emulator);
	for (RopDiscovery& rop : rops) {
		if (!used_rop.count(rop.entry.key))
			entries_.push_back(std::move(rop.entry));
	}
	std::stable_sort(entries_.begin(), entries_.end(),
		[](const CatalogEntry& a, const CatalogEntry& b) {
			const auto priority = [](ModelSource source) {
				switch (source) {
				case ModelSource::Both: return 0;
				case ModelSource::Emulator: return 1;
				case ModelSource::Rop: return 2;
				default: return 3;
				}
			};
			if (priority(a.source) != priority(b.source))
				return priority(a.source) < priority(b.source);
			const std::string a_name = Lower(a.displayName);
			const std::string b_name = Lower(b.displayName);
			if (a_name != b_name)
				return a_name < b_name;
			if (a.key != b.key)
				return a.key < b.key;
			return a.modelDir < b.modelDir;
		});
	loaded_ = true;
	return entries_;
}

const std::vector<CatalogEntry>& ModelCatalog::Models() {
	if (!loaded_)
		Refresh({});
	return entries_;
}

const CatalogEntry* ModelCatalog::FindByRomPath(const std::string& path) const {
	if (path.empty())
		return nullptr;
	for (const CatalogEntry& entry : entries_) {
		if (SamePath(entry.romPath, path) || SamePath(entry.modelDir, path))
			return &entry;
	}
	return nullptr;
}

const CatalogEntry* ModelCatalog::FindByModelDir(const std::string& path) const {
	if (path.empty())
		return nullptr;
	for (const CatalogEntry& entry : entries_) {
		if (SamePath(entry.modelDir, path))
			return &entry;
	}
	return nullptr;
}

const CatalogEntry* ModelCatalog::FindByRopModel(const std::string& name) const {
	const std::string needle = NormalizeName(name);
	if (needle.empty())
		return nullptr;
	const CatalogEntry* fallback = nullptr;
	for (const CatalogEntry& entry : entries_) {
		if (entry.ropModel.empty())
			continue;
		const std::string rop = NormalizeName(entry.ropModel);
		const bool exact = rop == needle;
		// Legacy toolchain names: "580" -> 580vnx, "880" -> 880btg.
		const bool legacy = needle.size() <= 3 &&
			std::all_of(needle.begin(), needle.end(), [](unsigned char ch) {
				return std::isdigit(ch) != 0;
			}) && rop.compare(0, needle.size(), needle) == 0;
		const bool partial = rop.find(needle) != std::string::npos;
		if (!exact && !legacy && !partial)
			continue;
		if (exact)
			return &entry;
		if (entry.source == ModelSource::Both)
			return &entry;
		if (!fallback)
			fallback = &entry;
	}
	return fallback;
}

const CatalogEntry* ModelCatalog::FindByHardwareTarget(const std::string& target) const {
	const std::string needle = CanonicalTarget(target);
	if (needle.empty())
		return nullptr;
	for (const CatalogEntry& entry : entries_) {
		if (!entry.hardwareTarget.empty() && CanonicalTarget(entry.hardwareTarget) == needle)
			return &entry;
	}
	return nullptr;
}

std::string ModelCatalog::ResolveHardwareTarget(const std::string& nameOrRopModel) const {
	const std::string needle = Lower(nameOrRopModel);
	if (const CatalogEntry* by_target = FindByHardwareTarget(needle))
		return by_target->hardwareTarget;
	if (const CatalogEntry* by_model = FindByRopModel(nameOrRopModel))
		return by_model->hardwareTarget;
	return {};
}

} // namespace casioemu::shell
