# SWAN C++17/20 Desktop Assistant - Token-Saving Rules
- NEVER read or search inside `build/`, `src_backup_*`, or `*.bak*` files.
- Active source files are strictly inside `src/` (`main.cpp`, `SwanHUD.h`, `Swan3DRenderer.h`, `SwanAgent.h`, `SwanVoice.h`, `SwanSystemController.h`, `SwanDataStructures.h`, `SwanMemory.h`, `SwanIntent.h`, `SwanLocalization.h`, `SwanSkill.h`, `SwanSecurity.h`, `SwanLicense.h`, `SwanGemini.h`, `SwanGuide.h`, `SwanApp.h`).
- Be concise: apply direct edits, skip long explanations, and verify with `cmake --build --preset msvc-release`.
