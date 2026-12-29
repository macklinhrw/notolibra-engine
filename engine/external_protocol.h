// Copyright 2026 The Notolibra Authors
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Custom URL scheme / external protocol handling (e.g. riotclient://,
// zoommtg://, slack://, discord://, mailto:). Resolves the registered macOS
// application via NSWorkspace on a worker thread, prompts the app with
// NE_UI_EXTERNAL_PROTOCOL (unless the user checked "Always allow" for this
// origin + scheme), and launches the URL via NSWorkspace on approval.

#ifndef NOTOLIBRA_ENGINE_EXTERNAL_PROTOCOL_H_
#define NOTOLIBRA_ENGINE_EXTERNAL_PROTOCOL_H_

#include <optional>

#include "base/functional/callback_forward.h"
#include "content/public/browser/frame_tree_node_id.h"
#include "services/network/public/mojom/web_sandbox_flags.mojom-forward.h"
#include "ui/base/page_transition_types.h"
#include "url/gurl.h"
#include "url/origin.h"

namespace content {
class RenderFrameHost;
class WebContents;
}

namespace notolibra {

// Handles a navigation to an external protocol scheme from
// BrowserClient::HandleExternalProtocol. Returns true when handled (Chromium
// completes the navigation with ERR_ABORTED, leaving the current page intact)
// or false when the scheme is denied or cannot be handled.
bool HandleExternalProtocolRequest(
    const GURL& url,
    base::RepeatingCallback<content::WebContents*()> web_contents_getter,
    bool is_primary_main_frame,
    bool is_in_fenced_frame_tree,
    network::mojom::WebSandboxFlags sandbox_flags,
    ui::PageTransition page_transition,
    bool has_user_gesture,
    const std::optional<url::Origin>& initiating_origin,
    content::RenderFrameHost* initiator_document);

}  // namespace notolibra

#endif  // NOTOLIBRA_ENGINE_EXTERNAL_PROTOCOL_H_
