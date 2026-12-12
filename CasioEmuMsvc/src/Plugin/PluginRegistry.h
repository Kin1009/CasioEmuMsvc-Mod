	// Preferred install entry point for UI buttons. Opens the native,
	// callback-based file picker (never the one-shot ImGui popup) and calls
	// `callback(success, error)` after installing the chosen package. The
	// callback is not invoked when the user cancels the picker.
	void RequestInstall(std::function<void(bool, std::string)> callback);
	// Re-evaluate entries that were marked Invalid because they are legacy
	// plain-Mach-O .plugin modules loaded by the early architecture pass. Safe
	// to call before or after Initialize().
	void ReconcileArchitectureModules();