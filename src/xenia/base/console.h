/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2021 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_BASE_CONSOLE_H_
#define XENIA_BASE_CONSOLE_H_

namespace xe {

// Returns true if there is a user-visible console attached to receive stdout.
bool has_console_attached();

void AttachConsole();

// For an unattended run: keeps stdout and stderr where the launcher redirected
// them (a file or pipe) and binds the others to the launching console.
void AttachConsoleForStdio();

// Readies stdout for text a person reads before this process exits, such as
// --help: a redirect, this program's console or the console of the shell that
// started it. Returns false when stdout reaches none of them.
bool BeginConsoleOutput();

// Ends that text. A shell doesn't wait for a GUI program and drew its prompt
// before the text so it is asked to draw it again.
void EndConsoleOutput();

}  // namespace xe

#endif  // XENIA_BASE_CONSOLE_H_
