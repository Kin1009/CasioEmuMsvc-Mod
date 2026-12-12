// Manifest permissions -> ScriptRuntime capability bits.  The runtime gates
// every host function against this mask; scripts cannot modify it.
unsigned ScriptPermissionsFor(const Manifest& manifest) {
	unsigned mask = 0;
	if (manifest.HasPermission("emulator.read"))
		mask |= static_cast<unsigned>(ScriptPermission::Read);
	if (manifest.HasPermission("emulator.write"))
		mask |= static_cast<unsigned>(ScriptPermission::Write);
	if (manifest.HasPermission("emulator.inject"))
		mask |= static_cast<unsigned>(ScriptPermission::Inject);
	if (manifest.HasPermission("ui.shell"))
		mask |= static_cast<unsigned>(ScriptPermission::Shell);
	return mask;
}

}

// miniz does not apply Unix permission bits on extraction. A packaged .plugin
// installed at runtime is extracted on the registry path (not the arch pass),
// so make its embedded dylibs mappable here as well. Safe on a warm cache.
void MakeEmbeddedDylibsExecutable(const std::filesystem::path& root) {
	for (const auto& relative : FindEmbeddedDylibs(root)) {
		const std::filesystem::path file = root / relative;
		struct stat st{};
		if (::stat(file.c_str(), &st) == 0)
			::chmod(file.c_str(), static_cast<mode_t>(st.st_mode | 0111));
	}
		MakeEmbeddedDylibsExecutable(entry.package.root);
		// Script plugins are data only: reject any native binary in the ZIP
		// (tagged or not) so iPadOS installs never depend on dlopen.
		if (entry.package.manifest.type == PluginType::Script && !entry.embeddedDylibs.empty()) {
			entry.state = "Error";
			entry.error = "script.native: script plugins must not contain native binaries";
			LogLine("[ERROR] " + file.filename().string() + ": " + entry.error);
			m_entries.push_back(std::move(entry));
			return;
		}
	const Manifest& manifest = entry.package.manifest;
	std::string source;
	std::string error;
	const std::filesystem::path script_path = entry.package.root / manifest.entryPoint;
	if (!ReadTextFile(script_path, source, error)) {
void PluginRegistry::RequestInstall(std::function<void(bool, std::string)> callback) {
	// PickPluginFileAsync uses the native (callback-based) file dialog, so the
	// one-shot ImGui popup path above is never on the install path anymore.
	Host().PickPluginFileAsync([this, callback](std::string path) {
		if (path.empty())
			return; // user cancelled; leave UI status untouched
		std::string error;
		const bool ok = Instance().InstallFromFile(path, &error);
		if (!ok)
			LogLine("[ERROR] Install failed: " + error);
		if (callback)
			callback(ok, error);
	});
}
