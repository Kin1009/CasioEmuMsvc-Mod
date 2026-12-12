#pragma once
// Dedicated editor / IDE for RAC compiler sources (.rsc).
//
// The RAC assembler language is RSC.  It is not CWiz or Wiz: it uses
// @section.<name> / @set.<name> / @build directives, `lbl`, `hex`, `adr`,
// `eval`, gadget mnemonics and ROP launcher chains.  This window therefore has
// its own build pipeline (wiz::build_rop_rac) and its own chain preview while
// reusing the shared syntax palette and diagnostic colours with WizToolchain.
//
// Registration: Ui.cpp creates tool windows in CreateToolWindowList().  Add
//
//     #include "RscEditor.h"
//     ...
//     windows.push_back(CreateRscEditorWindow());
//
// next to the existing CreateToolchainWindow() call to expose it as a tool tab.
// Ui.cpp / Shell.cpp are deliberately not modified by this change; a shell
// overlay can also route a .rsc document to this window through the standard
// UIWindow::OpenEditorDocument() hook implemented below.

#include "Ui.hpp"

UIWindow* CreateRscEditorWindow();
