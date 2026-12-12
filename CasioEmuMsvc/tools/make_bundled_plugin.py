    # ui.shell is necessary AND sufficient for this core.  Per
    # PluginPermissions.cpp it grants Capability::Shell + Window + Theme +
    # Native: Window is needed by AddWindow/GetImGuiContext, and Native is what
    # PluginRegistry checks when dlopen'ing nativeEntry.  The arch provider is
    # registered through fPluginLoadArch, which runs on the host's trusted,
    # ungated bootstrap path, so Capability::Arch is NOT required here.
    # Do NOT add "arch": older target hosts do not know that permission and
    # reject the manifest with "unknown permission 'arch'".  Do NOT add
    # emulator.read/emulator.write either: the plugin uses the direct cg100_*
    # C ABI exports, not the gated PluginApi emulator capabilities.