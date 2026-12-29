// Copyright 2026 The Notolibra Authors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "notolibra/engine/external_protocol.h"

#import <AppKit/AppKit.h>

#include <string>
#include <string_view>

#include "base/command_line.h"
#include "base/containers/fixed_flat_set.h"
#include "base/functional/bind.h"
#include "base/logging.h"
#include "base/memory/weak_ptr.h"
#include "base/strings/escape.h"
#include "base/strings/string_util.h"
#include "base/strings/sys_string_conversions.h"
#include "base/task/thread_pool.h"
#include "content/public/browser/browser_thread.h"
#include "content/public/browser/navigation_controller.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/weak_document_ptr.h"
#include "content/public/browser/web_contents.h"
#include "net/base/apple/url_conversions.h"
#include "notolibra/engine/browser_context.h"
#include "notolibra/engine/engine.h"
#include "notolibra/engine/tab.h"
#include "services/network/public/cpp/is_potentially_trustworthy.h"
#include "services/network/public/mojom/web_sandbox_flags.mojom.h"
#include "third_party/blink/public/mojom/devtools/console_message.mojom.h"

namespace notolibra {

namespace {

// Verification runs pass this switch so external-protocol dialogs, persistence
// and launches can be tested end-to-end without opening a real desktop app.
constexpr char kExternalProtocolDryRunSwitch[] =
    "notolibra-external-protocol-dry-run";

// Schemes refused for external OS launch (Chrome's list + dangerous macOS
// schemes such as ssh/sftp/telnet/smb/vnc/x-man-page/shortcuts).
constexpr auto kDeniedSchemes = base::MakeFixedFlatSet<std::string_view>({
    "about",
    "afp",
    "applescript",
    "blob",
    "chrome",
    "chrome-extension",
    "chrome-untrusted",
    "cifs",
    "data",
    "devtools",
    "disk",
    "disks",
    "file",
    "filesystem",
    "ftp",
    "hcp",
    "http",
    "https",
    "ie.http",
    "javascript",
    "ldap",
    "ldaps",
    "mk",
    "ms-help",
    "nfs",
    "nntp",
    "rdp",
    "res",
    "rlogin",
    "sftp",
    "shell",
    "shortcuts",
    "smb",
    "ssh",
    "telnet",
    "vbscript",
    "view-source",
    "vnc",
    "vnd.ms.radio",
    "ws",
    "wss",
    "x-man-page",
});

constexpr std::string_view kLocalOnlySchemePrefix = "local+";

struct HandlerInfo {
  bool has_handler = false;
  bool is_self = false;
  std::string app_name;
};

void LogConsole(const content::WeakDocumentPtr& initiator,
                Tab* fallback_tab,
                blink::mojom::ConsoleMessageLevel level,
                const std::string& message) {
  if (content::RenderFrameHost* rfh = initiator.AsRenderFrameHostIfValid()) {
    rfh->AddMessageToConsole(level, message);
    return;
  }
  if (fallback_tab && fallback_tab->web_contents()) {
    if (content::RenderFrameHost* rfh =
            fallback_tab->web_contents()->GetPrimaryMainFrame()) {
      rfh->AddMessageToConsole(level, message);
    }
  }
}

bool IsSelfBundleId(NSString* bundle_id) {
  if (!bundle_id || bundle_id.length == 0) {
    return false;
  }
  NSString* own = NSBundle.mainBundle.bundleIdentifier;
  if (own && [bundle_id isEqualToString:own]) {
    return true;
  }
  return [bundle_id isEqualToString:@"com.notolibra.app"] ||
         [bundle_id isEqualToString:@"com.notolibra.browser-host"] ||
         [bundle_id isEqualToString:@"com.learnlibra.app"];
}

// Runs on a worker thread: LaunchServices lookups may touch disk or IPC.
HandlerInfo LookupHandlerOnWorker(const GURL& url) {
  HandlerInfo info;
  @autoreleasepool {
    NSURL* ns_url = net::NSURLWithGURL(url);
    if (!ns_url) {
      return info;
    }
    NSURL* app_url =
        [NSWorkspace.sharedWorkspace URLForApplicationToOpenURL:ns_url];
    if (!app_url) {
      return info;
    }
    NSString* bundle_id = [NSBundle bundleWithURL:app_url].bundleIdentifier;
    if (IsSelfBundleId(bundle_id)) {
      info.has_handler = true;
      info.is_self = true;
      return info;
    }
    NSString* display =
        [NSFileManager.defaultManager displayNameAtPath:app_url.path];
    if (!display || display.length == 0) {
      display = [app_url.lastPathComponent stringByDeletingPathExtension];
    }
    info.has_handler = true;
    info.app_name = base::SysNSStringToUTF8(display ? display : @"");
  }
  return info;
}

void OpenExternalUrl(const GURL& url) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  if (base::CommandLine::ForCurrentProcess()->HasSwitch(
          kExternalProtocolDryRunSwitch)) {
    LOG(INFO) << "NotolibraEngine: external protocol (dry-run): "
              << url.possibly_invalid_spec();
    return;
  }
  @autoreleasepool {
    NSURL* ns_url = net::NSURLWithGURL(url);
    if (!ns_url) {
      LOG(WARNING) << "NotolibraEngine: cannot convert external URL to NSURL: "
                   << url.possibly_invalid_spec();
      return;
    }
    std::string spec = url.possibly_invalid_spec();
    NSWorkspaceOpenConfiguration* config =
        [NSWorkspaceOpenConfiguration configuration];
    config.activates = YES;
    [NSWorkspace.sharedWorkspace
                  openURL:ns_url
            configuration:config
        completionHandler:^(NSRunningApplication* app, NSError* error) {
          if (error) {
            LOG(WARNING) << "NotolibraEngine: NSWorkspace failed to open "
                         << spec << ": "
                         << base::SysNSStringToUTF8(error.localizedDescription);
          }
        }];
  }
}

bool IsStillValidTarget(Tab* tab,
                        bool had_initiator,
                        const content::WeakDocumentPtr& initiator_document,
                        bool require_origin_match,
                        const url::Origin& expected_main_origin) {
  if (!tab || !tab->web_contents()) {
    return false;
  }
  if (had_initiator) {
    content::RenderFrameHost* rfh = initiator_document.AsRenderFrameHostIfValid();
    if (!rfh || !rfh->IsActive() ||
        &rfh->GetPage() != &tab->web_contents()->GetPrimaryPage()) {
      return false;
    }
  }
  if (require_origin_match) {
    content::RenderFrameHost* main_rfh =
        tab->web_contents()->GetPrimaryMainFrame();
    if (!main_rfh || !main_rfh->IsActive() ||
        main_rfh->GetLastCommittedOrigin() != expected_main_origin) {
      return false;
    }
  }
  return true;
}

void FinishAfterHandlerLookup(base::WeakPtr<Tab> tab,
                              GURL escaped_url,
                              std::string scheme,
                              url::Origin permission_origin,
                              std::string display_origin_text,
                              bool may_remember,
                              bool had_initiator,
                              bool require_origin_match,
                              url::Origin expected_main_origin,
                              content::WeakDocumentPtr initiator_document,
                              HandlerInfo info) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  if (!tab || !tab->web_contents()) {
    return;
  }
  if (!IsStillValidTarget(tab.get(), had_initiator, initiator_document,
                          require_origin_match, expected_main_origin)) {
    tab->SetExternalProtocolPending(false);
    return;
  }
  if (!info.has_handler) {
    tab->SetExternalProtocolPending(false);
    LogConsole(
        initiator_document, tab.get(),
        blink::mojom::ConsoleMessageLevel::kError,
        "Failed to launch '" + escaped_url.possibly_invalid_spec() +
            "' because the scheme does not have a registered handler.");
    return;
  }
  if (info.is_self) {
    tab->SetExternalProtocolPending(false);
    return;
  }

  auto* browser_context =
      static_cast<BrowserContext*>(tab->web_contents()->GetBrowserContext());
  PermissionManager* permissions =
      browser_context ? browser_context->permission_manager() : nullptr;
  if (permissions && may_remember && !permission_origin.opaque() &&
      permissions->IsExternalProtocolAllowed(permission_origin, scheme)) {
    tab->SetExternalProtocolPending(false);
    LogConsole(initiator_document, tab.get(),
               blink::mojom::ConsoleMessageLevel::kInfo,
               "Launched external handler for '" +
                   escaped_url.possibly_invalid_spec() + "'.");
    OpenExternalUrl(escaped_url);
    return;
  }

  std::string url_text = escaped_url.spec();

  ne_ui_request request = {sizeof(ne_ui_request)};
  request.kind = NE_UI_EXTERNAL_PROTOCOL;
  request.tab = tab->handle();
  request.origin = {display_origin_text.data(), display_origin_text.size()};
  request.message = {info.app_name.data(), info.app_name.size()};
  request.detail = {scheme.data(), scheme.size()};
  request.url = {url_text.data(), url_text.size()};
  request.can_proceed = may_remember;

  GetEngine()->SendUiRequest(
      request, tab.get(),
      base::BindOnce(
          [](base::WeakPtr<Tab> tab, GURL escaped_url, std::string scheme,
             url::Origin permission_origin, bool may_remember,
             bool had_initiator, bool require_origin_match,
             url::Origin expected_main_origin,
             content::WeakDocumentPtr initiator_document,
             const ne_ui_response* response) {
            if (!tab || !tab->web_contents()) {
              return;
            }
            tab->SetExternalProtocolPending(false);
            if (!response || !response->accept) {
              return;
            }
            if (!IsStillValidTarget(tab.get(), had_initiator,
                                    initiator_document, require_origin_match,
                                    expected_main_origin)) {
              return;
            }
            auto* browser_context = static_cast<BrowserContext*>(
                tab->web_contents()->GetBrowserContext());
            if (response->remember && may_remember &&
                !permission_origin.opaque() && browser_context &&
                !browser_context->IsOffTheRecord() &&
                browser_context->permission_manager()) {
              browser_context->permission_manager()->AllowExternalProtocol(
                  permission_origin, scheme);
            }
            LogConsole(initiator_document, tab.get(),
                       blink::mojom::ConsoleMessageLevel::kInfo,
                       "Launched external handler for '" +
                           escaped_url.possibly_invalid_spec() + "'.");
            OpenExternalUrl(escaped_url);
          },
          tab, std::move(escaped_url), scheme, std::move(permission_origin),
          may_remember, had_initiator, require_origin_match,
          std::move(expected_main_origin), std::move(initiator_document)));
}

}  // namespace

bool HandleExternalProtocolRequest(
    const GURL& url,
    base::RepeatingCallback<content::WebContents*()> web_contents_getter,
    bool is_primary_main_frame,
    bool is_in_fenced_frame_tree,
    network::mojom::WebSandboxFlags sandbox_flags,
    ui::PageTransition page_transition,
    bool has_user_gesture,
    const std::optional<url::Origin>& initiating_origin,
    content::RenderFrameHost* initiator_document) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  if (!url.is_valid()) {
    return false;
  }

  content::WebContents* web_contents = web_contents_getter.Run();
  content::WeakDocumentPtr weak_initiator =
      initiator_document ? initiator_document->GetWeakDocumentPtr()
                         : content::WeakDocumentPtr();

  std::string scheme = base::ToLowerASCII(url.GetScheme());
  if (scheme.size() <= 1 || kDeniedSchemes.contains(scheme) ||
      (initiating_origin.has_value() &&
       base::StartsWith(scheme, kLocalOnlySchemePrefix,
                        base::CompareCase::INSENSITIVE_ASCII)) ||
      is_in_fenced_frame_tree) {
    LogConsole(weak_initiator,
               web_contents ? Tab::FromWebContents(web_contents) : nullptr,
               blink::mojom::ConsoleMessageLevel::kError,
               "Not allowed to launch '" + url.possibly_invalid_spec() + "'.");
    return true;
  }

  if (!web_contents) {
    return false;
  }

  // Subframe launches always require a user gesture in addition to sandbox
  // allowance (Chrome's iframe sandbox check, crbug.com/40053861).
  if (!is_primary_main_frame) {
    using SandboxFlags = network::mojom::WebSandboxFlags;
    auto allow = [&](SandboxFlags flag) {
      return (static_cast<int32_t>(sandbox_flags) &
              static_cast<int32_t>(flag)) == 0;
    };
    bool allowed = has_user_gesture &&
                   (allow(SandboxFlags::kTopNavigationToCustomProtocols) ||
                    allow(SandboxFlags::kTopNavigationByUserActivation));
    if (!allowed) {
      LogConsole(
          weak_initiator, Tab::FromWebContents(web_contents),
          blink::mojom::ConsoleMessageLevel::kError,
          "Navigation to external protocol blocked by iframe sandbox.");
      return true;
    }
  }

  // When a target=_blank / window.open link points straight at an external
  // scheme, anchor the dialog on the initiator's already-shown tab rather than
  // an unadopted blank child tab.
  content::WebContents* prompt_contents = nullptr;
  if (web_contents->GetController().IsInitialNavigation() &&
      initiator_document) {
    prompt_contents =
        content::WebContents::FromRenderFrameHost(initiator_document);
  }
  if (!prompt_contents) {
    prompt_contents = web_contents;
  }
  prompt_contents = prompt_contents->GetOutermostWebContents();
  Tab* tab = prompt_contents ? Tab::FromWebContents(prompt_contents) : nullptr;
  if (!tab) {
    return false;
  }

  bool explicit_nav =
      ui::PageTransitionCoreTypeIs(page_transition, ui::PAGE_TRANSITION_TYPED) ||
      ui::PageTransitionCoreTypeIs(page_transition,
                                   ui::PAGE_TRANSITION_AUTO_BOOKMARK);

  // Coalesce back-to-back attempts while a prompt is already open.
  if (tab->external_protocol_pending()) {
    return true;
  }
  if (!has_user_gesture && !explicit_nav &&
      !tab->can_launch_external_protocol()) {
    LogConsole(weak_initiator, tab, blink::mojom::ConsoleMessageLevel::kError,
               "Not allowed to launch '" + url.possibly_invalid_spec() +
                   "' because a user gesture is required.");
    return true;
  }

  std::string escaped_spec = base::EscapeExternalHandlerValue(url.spec());
  GURL escaped_url(escaped_spec);
  if (!escaped_url.is_valid()) {
    return false;
  }

  // Keep permission_origin strictly separate from display_origin_text: opaque or
  // sandboxed origins MUST NOT unwrap their precursor origin to match or store
  // remembered auto-launch allowlist entries.
  url::Origin permission_origin;
  std::string display_origin_text;
  if (initiating_origin.has_value()) {
    if (initiating_origin->opaque()) {
      url::Origin precursor = url::Origin::Create(
          initiating_origin->GetTupleOrPrecursorTupleIfOpaque().GetURL());
      if (!precursor.opaque()) {
        display_origin_text = precursor.Serialize();
      }
    } else {
      permission_origin = *initiating_origin;
      display_origin_text = permission_origin.Serialize();
    }
  } else if (!explicit_nav && prompt_contents) {
    url::Origin main_origin =
        prompt_contents->GetPrimaryMainFrame()->GetLastCommittedOrigin();
    if (!main_origin.opaque()) {
      permission_origin = main_origin;
      display_origin_text = permission_origin.Serialize();
    }
  }
  const bool may_remember =
      !permission_origin.opaque() &&
      network::IsOriginPotentiallyTrustworthy(permission_origin);
  const bool had_initiator = initiator_document != nullptr;
  const bool require_origin_match = !explicit_nav;
  const url::Origin expected_main_origin =
      prompt_contents->GetPrimaryMainFrame()->GetLastCommittedOrigin();

  tab->ConsumeExternalProtocolAllowance();
  tab->SetExternalProtocolPending(true);

  base::ThreadPool::PostTaskAndReplyWithResult(
      FROM_HERE, {base::MayBlock(), base::TaskPriority::USER_VISIBLE},
      base::BindOnce(&LookupHandlerOnWorker, escaped_url),
      base::BindOnce(&FinishAfterHandlerLookup, tab->GetWeakPtr(),
                     std::move(escaped_url), std::move(scheme),
                     std::move(permission_origin),
                     std::move(display_origin_text), may_remember,
                     had_initiator, require_origin_match,
                     std::move(expected_main_origin),
                     std::move(weak_initiator)));
  return true;
}

}  // namespace notolibra
