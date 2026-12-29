// Copyright 2026 The Notolibra Authors
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Native V8 bindings for `window.chrome` (`app`, `csi()`, `loadTimes()`) in
// main-world script contexts, matching Chromium's `//chrome` renderer bindings
// so functions report `[native code]` rather than injected JavaScript source.

#ifndef NOTOLIBRA_ENGINE_RENDERER_CHROME_BINDINGS_H_
#define NOTOLIBRA_ENGINE_RENDERER_CHROME_BINDINGS_H_

#include "v8/include/v8-local-handle.h"

namespace v8 {
class Context;
}

namespace notolibra {

void InstallChromeBindings(v8::Local<v8::Context> context);

}  // namespace notolibra

#endif  // NOTOLIBRA_ENGINE_RENDERER_CHROME_BINDINGS_H_
