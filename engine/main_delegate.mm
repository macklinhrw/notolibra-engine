// Copyright 2026 The Notolibra Authors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "notolibra/engine/main_delegate.h"

#import <Foundation/Foundation.h>
#include <dlfcn.h>

#include "base/apple/bundle_locations.h"
#include "base/apple/foundation_util.h"
#include "base/base_switches.h"
#include "base/check.h"
#include "base/command_line.h"
#include "base/files/file_path.h"
#include "base/logging.h"
#include "base/memory/ref_counted_memory.h"
#include "base/path_service.h"
#include "base/strings/string_util.h"
#include "base/strings/sys_string_conversions.h"
#include "content/public/browser/browser_main_runner.h"
#include "content/public/common/content_paths.h"
#include "content/public/common/content_switches.h"
#include "content/public/common/webplugininfo.h"
#include "content/public/renderer/content_renderer_client.h"
#include "notolibra/engine/browser_client.h"
#include "notolibra/engine/engine.h"
#include "notolibra/engine/renderer/renderer_client.h"
#include "ui/base/l10n/l10n_util.h"
#include "ui/base/resource/resource_bundle.h"
#include "ui/display/display_switches.h"

namespace notolibra {

namespace {
constexpr char kBundleId[] = "com.notolibra.engine";
constexpr char kHelperName[] = "Notolibra Engine Helper";

bool IsValidBundleId(std::string_view id) {
  if (id.empty() || id.size() > 128) {
    return false;
  }
  for (char c : id) {
    if (!base::IsAsciiAlpha(c) && !base::IsAsciiDigit(c) && c != '.' &&
        c != '-' && c != '_') {
      return false;
    }
  }
  return true;
}
}  // namespace

base::FilePath FrameworkPath() {
  Dl_info info = {};
  CHECK(dladdr(reinterpret_cast<const void*>(&ne_api_version), &info));
  base::FilePath path(info.dli_fname);
  while (!path.empty() && path.Extension() != ".framework" &&
         path != path.DirName()) {
    path = path.DirName();
  }
  CHECK_EQ(path.Extension(), ".framework") << info.dli_fname;
  return path;
}

void SetUpBundlePaths() {
  base::FilePath framework = FrameworkPath();
  base::apple::SetOverrideFrameworkBundlePath(framework);
  // Children must share the browser's bundle id: the Mach port rendezvous
  // server is named after it. Derive per-app bundle ID from NSBundle.mainBundle
  // in the browser and propagate to children via kBaseBundleIdSwitch so
  // distinct host apps do not share GPU Metal caches or preference plists.
  std::string bundle_id = kBundleId;
  if (const base::CommandLine* cmd = base::CommandLine::ForCurrentProcess()) {
    if (cmd->HasSwitch(switches::kProcessType)) {
      std::string inherited = cmd->GetSwitchValueASCII(kBaseBundleIdSwitch);
      if (IsValidBundleId(inherited)) {
        bundle_id = std::move(inherited);
      }
    } else {
      @autoreleasepool {
        NSString* main_id = NSBundle.mainBundle.bundleIdentifier;
        if (main_id && main_id.length > 0) {
          std::string candidate = base::SysNSStringToUTF8(main_id);
          if (IsValidBundleId(candidate)) {
            bundle_id = std::move(candidate);
          }
        }
      }
    }
  }
  base::apple::SetBaseBundleIDOverride(bundle_id);
  base::FilePath helper = framework.Append("Helpers")
                              .Append(std::string(kHelperName) + ".app")
                              .Append("Contents")
                              .Append("MacOS")
                              .Append(kHelperName);
  base::PathService::OverrideAndCreateIfNeeded(
      content::CHILD_PROCESS_EXE, helper, /*is_absolute=*/true,
      /*create=*/false);
}

std::u16string ContentClient::GetLocalizedString(int message_id) {
  return l10n_util::GetStringUTF16(message_id);
}

std::string_view ContentClient::GetDataResource(
    int resource_id,
    ui::ResourceScaleFactor scale_factor) {
  return ui::ResourceBundle::GetSharedInstance().GetRawDataResourceForScale(
      resource_id, scale_factor);
}

scoped_refptr<base::RefCountedMemory> ContentClient::GetDataResourceBytes(
    int resource_id) {
  return ui::ResourceBundle::GetSharedInstance().LoadDataResourceBytes(
      resource_id);
}

std::string ContentClient::GetDataResourceString(int resource_id) {
  return ui::ResourceBundle::GetSharedInstance().LoadDataResourceString(
      resource_id);
}

gfx::Image& ContentClient::GetNativeImageNamed(int resource_id) {
  return ui::ResourceBundle::GetSharedInstance().GetNativeImageNamed(
      resource_id);
}

void ContentClient::AddPlugins(std::vector<content::WebPluginInfo>* plugins) {
  // PDFs open in the app (pdf.h), so pages are told there is a PDF viewer,
  // as Chrome's, Electron's and CEF's are: navigator.pdfViewerEnabled, and
  // navigator.plugins and mimeTypes list Chrome's five PDF viewers and its
  // two PDF types (Blink makes the lists from one plugin with
  // application/pdf). Stock Chromium never reports empty lists. The plugin
  // is never created: the PDF throttle answers PDF navigations, and the
  // app's script turns <embed> and <object> PDFs into frames.
  Engine* engine = GetEngine();
  if (!engine || engine->pdf_directory.empty()) {
    return;
  }
  content::WebPluginInfo pdf;
  pdf.name = u"Chromium PDF Viewer";
  pdf.desc = u"Portable Document Format";
  pdf.path = base::FilePath(FILE_PATH_LITERAL("internal-pdf-viewer"));
  pdf.type = content::WebPluginInfo::PLUGIN_TYPE_BROWSER_INTERNAL_PLUGIN;
  content::WebPluginMimeType mime_type("application/pdf", "pdf",
                                       "Portable Document Format");
  pdf.mime_types.push_back(mime_type);
  plugins->push_back(pdf);
}

MainDelegate::MainDelegate() = default;
MainDelegate::~MainDelegate() = default;

std::optional<int> MainDelegate::BasicStartupComplete() {
  SetUpBundlePaths();
  base::CommandLine* command_line = base::CommandLine::ForCurrentProcess();
#if defined(OFFICIAL_BUILD)
  if (!command_line->HasSwitch(switches::kProcessType)) {
    // Defense-in-depth: official builds must never run with sandbox, web
    // security, TLS verification, or keychain protections disabled.
    static constexpr const char* kForbiddenOfficialSwitches[] = {
        "no-sandbox",
        "disable-web-security",
        "allow-file-access-from-files",
        "ignore-certificate-errors",
        "remote-debugging-port",
        "remote-debugging-pipe",
        "use-mock-keychain",
    };
    for (const char* sw : kForbiddenOfficialSwitches) {
      CHECK(!command_line->HasSwitch(sw))
          << "Forbidden security-disabling switch in official build: --" << sw;
    }
  }
#endif
  // Default to Remote Core Animation (CALayerHost): the GPU process renders
  // tiles and hardware video overlays directly into a remote CAContext hosted
  // by the app's layer tree, matching Chrome's low GPU/WindowServer CPU.
  // `--notolibra-frame-source=iosurface` restores single-IOSurface compositor
  // output (sRGB) for per-frame pixel checks; `=capture` uses Viz's video
  // capturer for comparison.
  const std::string frame_source =
      command_line->GetSwitchValueASCII(kFrameSourceSwitch);
  if (!command_line->HasSwitch(switches::kProcessType) &&
      frame_source == "iosurface") {
    std::string disabled =
        command_line->GetSwitchValueASCII(switches::kDisableFeatures);
    disabled += std::string(disabled.empty() ? "" : ",") +
                "RemoteCoreAnimationAPI";
    command_line->AppendSwitchASCII(switches::kDisableFeatures, disabled);
    if (!command_line->HasSwitch(switches::kForceDisplayColorProfile)) {
      command_line->AppendSwitchASCII(switches::kForceDisplayColorProfile,
                                      "srgb");
    }
  }
  return std::nullopt;
}

void MainDelegate::PreSandboxStartup() {
  NSString* pak = [base::apple::FrameworkBundle() pathForResource:@"notolibra_engine"
                                                           ofType:@"pak"];
  CHECK(pak) << "notolibra_engine.pak missing from "
             << base::apple::FrameworkBundlePath();
  ui::ResourceBundle::InitSharedInstanceWithPakPath(
      base::apple::NSStringToFilePath(pak));
}

std::variant<int, content::MainFunctionParams> MainDelegate::RunProcess(
    const std::string& process_type,
    content::MainFunctionParams main_function_params) {
  if (!process_type.empty()) {
    return std::move(main_function_params);
  }
  // The browser process: initialise, but don't run a loop. The UI thread's
  // task runner is attached to the host's run loop afterwards
  // (ne_app_attach_run_loop()).
  browser_runner_ = content::BrowserMainRunner::Create();
  int exit_code = browser_runner_->Initialize(std::move(main_function_params));
  if (exit_code >= 0) {
    LOG(ERROR) << "BrowserMainRunner::Initialize failed: " << exit_code;
    return exit_code;
  }
  return 0;
}

void MainDelegate::ShutdownBrowser() {
  if (browser_runner_) {
    browser_runner_->Shutdown();
    browser_runner_.reset();
  }
}

content::ContentClient* MainDelegate::CreateContentClient() {
  return &content_client_;
}

content::ContentBrowserClient* MainDelegate::CreateContentBrowserClient() {
  browser_client_ = std::make_unique<BrowserClient>();
  return browser_client_.get();
}

content::ContentRendererClient* MainDelegate::CreateContentRendererClient() {
  renderer_client_ = std::make_unique<RendererClient>();
  return renderer_client_.get();
}

}  // namespace notolibra
