#pragma once

#include <windows.h>

bool setupIsElevated();
int runSetupMode();
bool launchSetupExternalElevatedAndWait(DWORD& exitCode, bool pauseChild = false);
