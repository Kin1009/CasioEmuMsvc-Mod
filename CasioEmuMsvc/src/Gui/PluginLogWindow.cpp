			// Native picker + callback: the old synchronous InstallFromDialog
			// always reported "no file selected" because its ImGui popup was
			// never drawn. Status updates when the native dialog returns.
			registry.RequestInstall([this](bool installed, std::string error) {
				if (installed)
					m_status = "Installed .plugin package.";
				else
					m_status = "Install failed: " + (error.empty() ? std::string("unknown error") : error);
			});