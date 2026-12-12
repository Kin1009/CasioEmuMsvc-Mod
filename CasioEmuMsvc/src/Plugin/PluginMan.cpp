#include "PlatformTags.h"
#include "PluginRegistry.h"
#include <iostream>
#include <fstream>
#include <algorithm>
#include <cctype>
#include <cstring> // std::strcmp for FindArchitectureProviderById()
std::vector<std::filesystem::path> ResolvePluginNativeModules(
	const std::filesystem::path& pluginFile,
	const std::filesystem::path& cacheDir,
	std::string* error) {
	const auto fail = [&](const std::string& message) -> std::vector<std::filesystem::path> {
		return { pluginFile };

	// ZIP container: metadata (plugin.json) + embedded native binaries.
	const auto selection = casioemu::plugin::SelectPlatformBinariesForRoot(package.root);
	std::vector<std::filesystem::path> modules;
	if (selection.status == casioemu::plugin::PlatformBinarySelection::Status::Matched) {
		// Load ONLY the best precedence tier.  PlatformTags has already
		// narrowed `matched` (exact os-arch > os-any > any-arch > any-any); the
		// explicit rank guard also keeps an any-* fallback from being loaded
		// beside a concrete binary here in the early architecture pass.
		for (size_t i = 0; i < selection.matched.size(); ++i) {
			if (selection.bestRank >= 0 && i < selection.matchedRanks.size() &&
				selection.matchedRanks[i] < selection.bestRank)
				continue;
			modules.push_back(selection.matched[i]);
		}
	}
	else if (selection.status == casioemu::plugin::PlatformBinarySelection::Status::NoMatch) {
		std::string available;
		for (const auto& key : selection.available) {
			if (!available.empty())
				available += ", ";
			available += key;
		}
		return fail(casioemu::plugin::NoCompatibleBinaryError() +
			(available.empty() ? std::string() : std::string(" (available: ") + available + ")") +
			" in " + pluginFile.filename().string());
	}
	else {
		// Legacy untagged ZIP: honour native_entry, then any embedded dylib.
		const std::filesystem::path native = FindEmbeddedNativeModule(package);
		if (native.empty())
			return fail(".plugin container has no native dylib: " + pluginFile.filename().string());
		modules.push_back(native);
	}

	MakeExtractedFilesExecutable(package.root);
	g_PluginLoadLog += "[ARCH] Extracted " + pluginFile.filename().string() +
		" -> " + package.root.string() + " (" + std::to_string(modules.size()) +
		" native module(s) for " + casioemu::plugin::CurrentPlatformKey() +
		(selection.status == casioemu::plugin::PlatformBinarySelection::Status::Matched
			? std::string(", tier: ") + casioemu::plugin::PlatformMatchRankName(selection.bestRank)
			: std::string()) + ")\n";
	if (error)
		error->clear();
	return modules;
}

std::filesystem::path ResolvePluginNativeModule(
	const std::filesystem::path& pluginFile,
	const std::filesystem::path& cacheDir,
	std::string* error) {
	const auto modules = ResolvePluginNativeModules(pluginFile, cacheDir, error);
	return modules.empty() ? std::filesystem::path{} : modules.front();
		const auto modules = ResolvePluginNativeModules(path, cacheDir, &error);
		if (modules.empty()) {
		// Load EVERY binary that matches the current OS+architecture.  A
		// package may ship several arch plugins for the same platform.
		for (const auto& module : modules) {
			const std::string p = module.string();
			void* h = dlopen(p.c_str(), RTLD_NOW | RTLD_GLOBAL);
			if (!h) {
				g_PluginLoadLog += "[ARCH] dlopen failed for " + p + ": " + std::string(dlerror()) + "\n";
				continue;
			}
			MarkArchitectureModuleLoaded(module);
			auto load = reinterpret_cast<PluginLoadArch>(dlsym(h, "fPluginLoadArch"));
			if (load) {
				load(g_pluginapi);
				g_PluginLoadLog += "[ARCH] Registered via " + p + "\n";
			}
			else {
				g_PluginLoadLog += "[ARCH] No fPluginLoadArch export in " + p + "\n";
			}