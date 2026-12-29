// Copyright 2026 The Notolibra Authors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "notolibra/engine/browser_client.h"

#include <algorithm>
#include <iterator>
#include <utility>

#include "base/apple/foundation_util.h"
#include "base/command_line.h"
#include "base/compiler_specific.h"
#include "base/containers/span.h"
#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/path_service.h"
#include "base/strings/utf_string_conversions.h"
#include "base/task/sequenced_task_runner.h"
#include "components/certificate_transparency/ct_known_logs.h"
#include "components/embedder_support/user_agent_utils.h"
#include "components/os_crypt/async/browser/keychain_key_provider.h"
#include "components/os_crypt/async/browser/os_crypt_async.h"
#include "components/os_crypt/common/keychain_password_mac.h"
#include "content/public/browser/certificate_request_result_type.h"
#include "content/public/browser/network_quality_observer_factory.h"
#include "content/public/browser/network_service_instance.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/service_worker_version_base_info.h"
#include "content/public/browser/web_contents.h"
#include "content/public/common/content_paths.h"
#include "crypto/sha2.h"
#include "media/mojo/mojom/speech_recognition.mojom.h"
#include "media/mojo/mojom/speech_recognizer.mojom.h"
#include "mojo/public/cpp/bindings/binder_map.h"
#include "mojo/public/cpp/bindings/pending_receiver.h"
#include "mojo/public/cpp/bindings/self_owned_receiver.h"
#include "net/base/auth.h"
#include "net/base/net_errors.h"
#include "net/cert/cert_status_flags.h"
#include "net/ssl/ssl_info.h"
#include "notolibra/engine/browser_context.h"
#include "notolibra/engine/engine.h"
#include "notolibra/engine/external_protocol.h"
#include "notolibra/engine/languages.h"
#include "notolibra/engine/pdf.h"
#include "notolibra/engine/request_filter.h"
#include "notolibra/engine/system_drag.h"
#include "notolibra/engine/tab.h"
#include "services/cert_verifier/public/mojom/cert_verifier_service_factory.mojom.h"
#include "services/network/public/cpp/cookie_encryption_provider_impl.h"
#include "services/network/public/cpp/network_quality_tracker.h"
#include "services/network/public/cpp/network_service_buildflags.h"
#include "services/network/public/mojom/ct_log_info.mojom.h"
#include "services/network/public/mojom/network_context.mojom.h"
#include "services/network/public/mojom/network_service.mojom.h"
#include "url/origin.h"
#include "third_party/blink/public/common/renderer_preferences/renderer_preferences.h"
#include "third_party/blink/public/common/user_agent/user_agent_metadata.h"
#include "third_party/blink/public/mojom/badging/badging.mojom.h"
#include "third_party/blink/public/mojom/digital_goods/digital_goods.mojom.h"
#include "third_party/blink/public/mojom/facilitated_payments/payment_link_handler.mojom.h"
#include "third_party/blink/public/mojom/persistent_renderer_prefs.mojom.h"
#include "third_party/blink/public/mojom/printing/web_printing.mojom.h"
#include "third_party/blink/public/mojom/subapps/sub_apps_service.mojom.h"
#include "third_party/blink/public/mojom/webshare/webshare.mojom.h"
#include "ui/display/screen.h"

namespace notolibra {

BrowserMainParts::BrowserMainParts() = default;
BrowserMainParts::~BrowserMainParts() = default;

void BrowserMainParts::ToolkitInitialized() {
  // Views and RenderWidgetHostViewMac need a display::Screen, which the
  // embedder provides (content_shell's ShellPlatformDelegate does the same).
  screen_ = std::make_unique<display::ScopedNativeScreen>();
}

int BrowserMainParts::PreMainMessageLoopRun() {
  // Our own Safe Storage keychain item, never Chromium's; under
  // --use-mock-keychain (verification runs) nothing reaches the keychain.
  Engine* engine = GetEngine();
  if (!engine->keychain_service.empty()) {
    KeychainPassword::GetServiceName() = engine->keychain_service;
    KeychainPassword::GetAccountName() = engine->keychain_account.empty()
                                             ? "Notolibra Engine"
                                             : engine->keychain_account;
  }
  std::vector<std::pair<os_crypt_async::OSCryptAsync::Precedence,
                        std::unique_ptr<os_crypt_async::KeyProvider>>>
      providers;
  providers.emplace_back(10u,
                         std::make_unique<os_crypt_async::KeychainKeyProvider>());
  os_crypt_ = std::make_unique<os_crypt_async::OSCryptAsync>(std::move(providers));
  cookie_encryption_ =
      std::make_unique<CookieEncryptionProviderImpl>(os_crypt_.get());
  // Network-quality signals for renderers and the network client hints
  // (as fuchsia's WebEngine sets them up).
  network_quality_tracker_ = std::make_unique<network::NetworkQualityTracker>(
      base::BindRepeating(&content::GetNetworkService));
  network_quality_observer_ =
      content::CreateNetworkQualityObserver(network_quality_tracker_.get());
  base::FilePath dir = GetEngine()->user_data_dir.Append("Default");
  browser_context_ = std::make_unique<BrowserContext>(
      dir, /*off_the_record=*/false, network_quality_tracker_.get(),
      engine->initial_permissions_json);
  return 0;
}

void BrowserMainParts::PostMainMessageLoopRun() {
  browser_context_.reset();
  network_quality_observer_.reset();
  network_quality_tracker_.reset();
  cookie_encryption_.reset();
  os_crypt_.reset();
}

BrowserClient::BrowserClient() = default;
BrowserClient::~BrowserClient() = default;

std::unique_ptr<content::BrowserMainParts> BrowserClient::CreateBrowserMainParts(
    bool is_integration_test) {
  auto parts = std::make_unique<BrowserMainParts>();
  main_parts_ = parts.get();
  return parts;
}

std::string BrowserClient::GetUserAgent() {
  // Chrome's reduced user agent: sites (Twitch among them) sniff for it.
  return embedder_support::BuildUserAgentFromProduct(
      "Chrome/" NE_CHROMIUM_MAJOR ".0.0.0");
}

blink::UserAgentMetadata BrowserClient::GetUserAgentMetadata() {
  // Chrome's own client hints, as a Chromium build sends them: the GREASE
  // brand and "Chromium" in brands and fullVersionList alike, and the
  // platform version. Until October 19, 2026 a hand-made list (Chromium and
  // "Notolibra", no GREASE, fullVersionList without the second brand, no
  // platform version) made sites that check browser consistency, such as
  // Cloudflare's challenge, ask again and again.
  return embedder_support::GetUserAgentMetadata();
}

std::string BrowserClient::GetAcceptLangs(content::BrowserContext* context) {
  return AcceptLanguages();
}

void BrowserClient::UpdateRendererPreferencesForWorker(
    content::BrowserContext* browser_context,
    blink::RendererPreferences* out_prefs) {
  out_prefs->accept_languages = AcceptLanguages();
}

namespace {

#if BUILDFLAG(IS_CT_SUPPORTED)
network::mojom::CTLogInfo::LogType ToMojoCTLogType(
    certificate_transparency::LogType log_type) {
  switch (log_type) {
    case certificate_transparency::LogType::kUnspecified:
      return network::mojom::CTLogInfo::LogType::kUnspecified;
    case certificate_transparency::LogType::kRFC6962:
      return network::mojom::CTLogInfo::LogType::kRFC6962;
    case certificate_transparency::LogType::kStaticCTAPI:
      return network::mojom::CTLogInfo::LogType::kStaticCTAPI;
  }
}

std::vector<network::mojom::CTLogInfoPtr> BuildStaticCtLogList() {
  const std::vector<std::pair<std::string, base::Time>> disqualified_logs =
      certificate_transparency::GetDisqualifiedLogs();
  std::vector<network::mojom::CTLogInfoPtr> log_list;
  for (const auto& ct_log : certificate_transparency::GetKnownLogs()) {
    auto info = network::mojom::CTLogInfo::New();
    info->public_key = std::string(ct_log.log_key, ct_log.log_key_length);
    info->id = crypto::SHA256HashString(info->public_key);
    info->name = ct_log.log_name;
    info->log_type = ToMojoCTLogType(ct_log.log_type);
    info->current_operator = ct_log.current_operator;

    auto it = std::lower_bound(
        disqualified_logs.begin(), disqualified_logs.end(), info->id,
        [](const auto& entry, const std::string& id) {
          return entry.first < id;
        });
    if (it != disqualified_logs.end() && it->first == info->id) {
      info->disqualified_at = it->second;
    }

    if (ct_log.previous_operators && ct_log.previous_operators_length > 0) {
      // SAFETY: static table generated in log_list-inc.cc.
      auto prev_ops = UNSAFE_BUFFERS(base::span(
          ct_log.previous_operators, ct_log.previous_operators_length));
      for (const auto& op : prev_ops) {
        auto entry = network::mojom::PreviousOperatorEntry::New();
        entry->name = op.name;
        entry->end_time = op.end_time;
        info->previous_operators.push_back(std::move(entry));
      }
    }
    log_list.push_back(std::move(info));
  }
  return log_list;
}
#endif  // BUILDFLAG(IS_CT_SUPPORTED)

}  // namespace

void BrowserClient::OnNetworkServiceCreated(
    network::mojom::NetworkService* network_service) {
#if BUILDFLAG(IS_CT_SUPPORTED)
  content::GetCertVerifierServiceFactory()->UpdateCtLogList(
      BuildStaticCtLogList(),
      certificate_transparency::GetLogListTimestamp(), base::DoNothing());
  network_service->UpdateCtLogList(BuildStaticCtLogList(), base::DoNothing());
#endif
}

void BrowserClient::ConfigureNetworkContextParams(
    content::BrowserContext* context,
    bool in_memory,
    const base::FilePath& relative_partition_path,
    network::mojom::NetworkContextParams* network_context_params,
    cert_verifier::mojom::CertVerifierCreationParams*
        cert_verifier_creation_params) {
  network_context_params->user_agent = GetUserAgent();
  // With Chrome's q-values; navigator.languages is the same list
  // (languages.h).
  network_context_params->accept_language = AcceptLanguageHeader();
  network_context_params->enable_zstd = true;
#if BUILDFLAG(IS_CT_SUPPORTED)
  network_context_params->enforce_chrome_ct_policy = true;
#endif
  if (in_memory) {
    return;
  }
  // The profile keeps its cookies, cache and network state on disk, as
  // Chrome lays them out (ProfileNetworkContextService).
  const base::FilePath base = context->GetPath().Append(relative_partition_path);
  auto paths = network::mojom::NetworkContextFilePaths::New();
  paths->data_directory = base.Append(FILE_PATH_LITERAL("Network"));
  paths->unsandboxed_data_path = base;
  paths->cookie_database_name = base::FilePath(FILE_PATH_LITERAL("Cookies"));
  paths->trust_token_database_name =
      base::FilePath(FILE_PATH_LITERAL("Trust Tokens"));
  paths->http_server_properties_file_name =
      base::FilePath(FILE_PATH_LITERAL("Network Persistent State"));
  paths->transport_security_persister_file_name =
      base::FilePath(FILE_PATH_LITERAL("TransportSecurity"));
  paths->reporting_and_nel_store_database_name =
      base::FilePath(FILE_PATH_LITERAL("Reporting and NEL"));
  paths->sct_auditing_pending_reports_file_name =
      base::FilePath(FILE_PATH_LITERAL("SCT Auditing Pending Reports"));
  paths->http_cache_directory = base.Append(FILE_PATH_LITERAL("Cache"));
  network_context_params->file_paths = std::move(paths);
  // Session cookies survive a restart, as the CEF pane's did (Chrome's
  // "Continue where you left off"): written to the database, and restored
  // from it at the next start. Without `restore_old_session_cookies`
  // Chromium writes them but deletes them as it loads the database, which
  // the engine did until October 19, 2026.
  network_context_params->persist_session_cookies = true;
  network_context_params->restore_old_session_cookies = true;
  network_context_params->enable_encrypted_cookies = true;
  if (main_parts_ && main_parts_->cookie_encryption()) {
    network_context_params->cookie_encryption_provider =
        main_parts_->cookie_encryption()->BindNewRemote();
  }
}

std::vector<base::FilePath> BrowserClient::GetNetworkContextsParentDirectory() {
  return {GetEngine()->user_data_dir};
}

base::FilePath BrowserClient::GetChildProcessPath(int child_flags) {
  // One helper app for every child process type. (Chromium otherwise picks
  // "<helper> (Renderer).app" and the like when the host app is a bundle.)
  base::FilePath path;
  base::PathService::Get(content::CHILD_PROCESS_EXE, &path);
  return path;
}

void BrowserClient::AppendExtraCommandLineSwitches(
    base::CommandLine* command_line,
    int child_process_id) {
  const std::string_view bundle_id = base::apple::BaseBundleID();
  if (!bundle_id.empty()) {
    command_line->AppendSwitchASCII(kBaseBundleIdSwitch, bundle_id);
  }
}

namespace {

// HTTP sign-in as data: the app asks for a user name and password
// (NE_UI_HTTP_AUTH). Destroying the delegate cancels the request.
class LoginDelegate : public content::LoginDelegate {
 public:
  LoginDelegate(const net::AuthChallengeInfo& auth_info,
                content::WebContents* web_contents,
                const GURL& url,
                LoginAuthRequiredCallback callback)
      : callback_(std::move(callback)) {
    // Not from inside CreateLoginDelegate: the app may answer at once.
    base::SequencedTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE,
        base::BindOnce(&LoginDelegate::Ask, weak_factory_.GetWeakPtr(),
                       auth_info, web_contents ? web_contents->GetWeakPtr()
                                               : nullptr,
                       url));
  }

  ~LoginDelegate() override {
    weak_factory_.InvalidateWeakPtrs();
    callback_.Reset();
    if (request_id_) {
      if (Engine* engine = GetEngine()) {
        engine->CancelRequest(request_id_);
      }
    }
  }

 private:
  void Ask(net::AuthChallengeInfo auth_info,
           base::WeakPtr<content::WebContents> web_contents,
           GURL url) {
    Tab* tab = web_contents ? Tab::FromWebContents(web_contents.get()) : nullptr;
    std::string origin = auth_info.challenger.Serialize();
    std::string realm = auth_info.realm;
    std::string spec = url.spec();
    std::string scheme = auth_info.scheme;
    ne_ui_request request = {sizeof(ne_ui_request)};
    request.kind = NE_UI_HTTP_AUTH;
    request.tab = tab ? tab->handle() : nullptr;
    request.origin = {origin.data(), origin.size()};
    request.message = {realm.data(), realm.size()};
    request.detail = {scheme.data(), scheme.size()};
    request.url = {spec.data(), spec.size()};
    request.can_proceed = !auth_info.is_proxy;
    request_id_ = GetEngine()->SendUiRequest(
        request, tab,
        base::BindOnce(&LoginDelegate::Answered, weak_factory_.GetWeakPtr()));
  }

  void Answered(const ne_ui_response* response) {
    request_id_ = 0;
    if (!callback_) {
      return;
    }
    if (response && response->accept) {
      auto text = [](ne_string_view view) {
        return view.data ? std::string(view.data, view.length) : std::string();
      };
      std::move(callback_).Run(net::AuthCredentials(
          base::UTF8ToUTF16(text(response->text)),
          base::UTF8ToUTF16(text(response->secret))));
    } else {
      std::move(callback_).Run(std::nullopt);
    }
  }

  LoginAuthRequiredCallback callback_;
  ne_request_id request_id_ = 0;
  base::WeakPtrFactory<LoginDelegate> weak_factory_{this};
};

// No-op/unavailable stubs for web-exposed Blink & Media Mojo interfaces whose
// real binders live in //chrome rather than //content. BrowserInterfaceBroker
// terminates the renderer with RESULT_CODE_KILLED_BAD_MESSAGE (reason 123) if
// a page requests an unbound interface (e.g. X.com/Discord/Slack calling
// navigator.setAppBadge(), or navigator.share(), SpeechRecognition.available(),
// view-source line wrapping).
template <typename Interface>
void EmptyFrameBinder(content::RenderFrameHost*,
                      mojo::PendingReceiver<Interface>) {}

template <typename Interface, typename Impl, typename Context>
void BindSelfOwned(Context, mojo::PendingReceiver<Interface> receiver) {
  mojo::MakeSelfOwnedReceiver(std::make_unique<Impl>(), std::move(receiver));
}

class StubBadgeService : public blink::mojom::BadgeService {
 public:
  void SetBadge(blink::mojom::BadgeValuePtr value) override {}
  void ClearBadge() override {}
};

class StubPersistentRendererPrefsService
    : public blink::mojom::PersistentRendererPrefsService {
 public:
  void SetViewSourceLineWrapping(bool value) override {}
};

class StubShareService : public blink::mojom::ShareService {
 public:
  void Share(const std::string& title,
             const std::string& text,
             const GURL& url,
             std::vector<blink::mojom::SharedFilePtr> files,
             ShareCallback callback) override {
    std::move(callback).Run(blink::mojom::ShareError::CANCELED);
  }
};

class StubOnDeviceSpeechRecognition
    : public media::mojom::OnDeviceSpeechRecognition {
 public:
  void Available(const std::vector<std::string>& languages,
                 media::mojom::SpeechRecognitionQuality quality,
                 AvailableCallback callback) override {
    std::move(callback).Run(media::mojom::AvailabilityStatus::kUnavailable);
  }

  void Install(const std::vector<std::string>& languages,
               media::mojom::SpeechRecognitionQuality quality,
               InstallCallback callback) override {
    std::move(callback).Run(false);
  }
};

}  // namespace

std::unique_ptr<content::LoginDelegate> BrowserClient::CreateLoginDelegate(
    const net::AuthChallengeInfo& auth_info,
    content::WebContents* web_contents,
    content::BrowserContext* browser_context,
    const content::GlobalRequestID& request_id,
    bool is_request_for_primary_main_frame_navigation,
    bool is_request_for_navigation,
    const GURL& url,
    scoped_refptr<net::HttpResponseHeaders> response_headers,
    bool first_auth_attempt,
    content::GuestPageHolder* guest_page_holder,
    content::LoginDelegate::LoginAuthRequiredCallback auth_required_callback) {
  // Suppress HTTP auth prompts from cross-origin subresources (Chrome's
  // anti-phishing rule: embedded images/scripts must not prompt for logins).
  if (!is_request_for_navigation && !auth_info.is_proxy && web_contents) {
    const url::Origin main_origin =
        web_contents->GetPrimaryMainFrame()->GetLastCommittedOrigin();
    if (main_origin.opaque() ||
        !main_origin.IsSameOriginWith(auth_info.challenger.GetURL())) {
      std::move(auth_required_callback).Run(std::nullopt);
      return nullptr;
    }
  }
  return std::make_unique<LoginDelegate>(auth_info, web_contents, url,
                                         std::move(auth_required_callback));
}

void BrowserClient::AllowCertificateError(
    content::WebContents* web_contents,
    int cert_error,
    const net::SSLInfo& ssl_info,
    const GURL& request_url,
    bool is_primary_main_frame_request,
    bool strict_enforcement,
    base::OnceCallback<void(content::CertificateRequestResultType)> callback) {
  // Subresources with bad certificates are refused without asking, as Chrome
  // does; the page itself asks the app (NE_UI_CERTIFICATE_ERROR).
  Tab* tab = web_contents ? Tab::FromWebContents(web_contents) : nullptr;
  if (!is_primary_main_frame_request || !tab ||
      cert_error == net::ERR_CERT_REVOKED ||
      (ssl_info.cert_status & net::CERT_STATUS_REVOKED)) {
    std::move(callback).Run(content::CERTIFICATE_REQUEST_RESULT_TYPE_DENY);
    return;
  }
  std::string error = net::ErrorToString(cert_error);
  std::string host = request_url.GetHost();
  std::string spec = request_url.spec();
  ne_ui_request request = {sizeof(ne_ui_request)};
  request.kind = NE_UI_CERTIFICATE_ERROR;
  request.tab = tab->handle();
  request.origin = {host.data(), host.size()};
  request.message = {host.data(), host.size()};
  request.detail = {error.data(), error.size()};
  request.url = {spec.data(), spec.size()};
  // HSTS sites can't be proceeded past (strict enforcement).
  request.can_proceed = !strict_enforcement;
  GetEngine()->SendUiRequest(
      request, tab,
      base::BindOnce(
          [](bool strict,
             base::OnceCallback<void(content::CertificateRequestResultType)>
                 callback,
             const ne_ui_response* response) {
            std::move(callback).Run(
                response && response->accept && !strict
                    ? content::CERTIFICATE_REQUEST_RESULT_TYPE_CONTINUE
                    : content::CERTIFICATE_REQUEST_RESULT_TYPE_DENY);
          },
          strict_enforcement, std::move(callback)));
}

void BrowserClient::CreateThrottlesForNavigation(
    content::NavigationThrottleRegistry& registry) {
  InstallDocumentFilter(registry);
}

void BrowserClient::WillCreateURLLoaderFactory(
    content::BrowserContext* browser_context,
    content::RenderFrameHost* frame,
    int render_process_id,
    URLLoaderFactoryType type,
    const url::Origin& request_initiator,
    const net::IsolationInfo& isolation_info,
    std::optional<int64_t> navigation_id,
    ukm::SourceIdObj ukm_source_id,
    network::URLLoaderFactoryBuilder& factory_builder,
    mojo::PendingRemote<network::mojom::TrustedURLLoaderHeaderClient>*
        header_client,
    bool* bypass_redirect_checks,
    bool* disable_secure_dns,
    network::mojom::URLLoaderFactoryOverridePtr* factory_override,
    scoped_refptr<base::SequencedTaskRunner> navigation_response_task_runner,
    bool is_for_network_service) {
  // Every page's requests pass the app's content filter (request_filter.h).
  content::WebContents* contents =
      frame ? content::WebContents::FromRenderFrameHost(frame) : nullptr;
  Tab* tab = contents ? Tab::FromWebContents(contents) : nullptr;
  InstallRequestFilter(factory_builder, tab ? tab->id() : 0);
}

bool BrowserClient::IsDragAllowedByPolicy(
    const content::ClipboardEndpoint& source,
    const content::DropData& drop_data) {
  if (MayStartSystemDrag()) {
    return true;
  }
  EndRefusedDrag(source);
  return false;
}

bool BrowserClient::HandleExternalProtocol(
    const GURL& url,
    base::RepeatingCallback<content::WebContents*()> web_contents_getter,
    content::FrameTreeNodeId frame_tree_node_id,
    content::NavigationUIData* navigation_data,
    bool is_primary_main_frame,
    bool is_in_fenced_frame_tree,
    network::mojom::WebSandboxFlags sandbox_flags,
    ui::PageTransition page_transition,
    bool has_user_gesture,
    const std::optional<url::Origin>& initiating_origin,
    content::RenderFrameHost* initiator_document,
    const net::IsolationInfo& isolation_info,
    mojo::PendingRemote<network::mojom::URLLoaderFactory>* out_factory) {
  return HandleExternalProtocolRequest(
      url, std::move(web_contents_getter),
      is_primary_main_frame, is_in_fenced_frame_tree, sandbox_flags,
      page_transition, has_user_gesture, initiating_origin, initiator_document);
}

void BrowserClient::RegisterBrowserInterfaceBindersForFrame(
    content::RenderFrameHost* render_frame_host,
    mojo::BinderMapWithContext<content::RenderFrameHost*>* map) {
  map->Add<blink::mojom::BadgeService>(
      &BindSelfOwned<blink::mojom::BadgeService, StubBadgeService,
                     content::RenderFrameHost*>);
  map->Add<blink::mojom::PersistentRendererPrefsService>(
      &BindSelfOwned<blink::mojom::PersistentRendererPrefsService,
                     StubPersistentRendererPrefsService,
                     content::RenderFrameHost*>);
  map->Add<blink::mojom::ShareService>(
      &BindSelfOwned<blink::mojom::ShareService, StubShareService,
                     content::RenderFrameHost*>);
  map->Add<media::mojom::OnDeviceSpeechRecognition>(
      &BindSelfOwned<media::mojom::OnDeviceSpeechRecognition,
                     StubOnDeviceSpeechRecognition,
                     content::RenderFrameHost*>);
  map->Add<media::mojom::SpeechRecognitionRecognizerClient>(
      &EmptyFrameBinder<media::mojom::SpeechRecognitionRecognizerClient>);
  map->Add<blink::mojom::SubAppsService>(
      &EmptyFrameBinder<blink::mojom::SubAppsService>);
  map->Add<blink::mojom::WebPrintingService>(
      &EmptyFrameBinder<blink::mojom::WebPrintingService>);
  map->Add<payments::mojom::DigitalGoodsFactory>(
      &EmptyFrameBinder<payments::mojom::DigitalGoodsFactory>);
  map->Add<payments::facilitated::mojom::PaymentLinkHandler>(
      &EmptyFrameBinder<payments::facilitated::mojom::PaymentLinkHandler>);
}

void BrowserClient::RegisterBrowserInterfaceBindersForServiceWorker(
    content::BrowserContext* browser_context,
    const content::ServiceWorkerVersionBaseInfo& service_worker_version_info,
    mojo::BinderMapWithContext<const content::ServiceWorkerVersionBaseInfo&>*
        map) {
  map->Add<blink::mojom::BadgeService>(
      &BindSelfOwned<blink::mojom::BadgeService, StubBadgeService,
                     const content::ServiceWorkerVersionBaseInfo&>);
}

std::vector<std::unique_ptr<blink::URLLoaderThrottle>>
BrowserClient::CreateURLLoaderThrottles(
    const network::ResourceRequest& request,
    content::BrowserContext* browser_context,
    const base::RepeatingCallback<content::WebContents*()>& wc_getter,
    content::NavigationUIData* navigation_ui_data,
    content::FrameTreeNodeId frame_tree_node_id,
    std::optional<int64_t> navigation_id) {
  std::vector<std::unique_ptr<blink::URLLoaderThrottle>> throttles;
  // PDFs open in the app instead of downloading (pdf.h).
  if (auto pdf = MaybeCreatePdfThrottle(request, frame_tree_node_id,
                                        navigation_id)) {
    throttles.push_back(std::move(pdf));
  }
  return throttles;
}

BrowserContext* BrowserClient::browser_context() {
  return main_parts_ ? main_parts_->browser_context() : nullptr;
}

network::NetworkQualityTracker* BrowserClient::network_quality_tracker() {
  return main_parts_ ? main_parts_->network_quality_tracker() : nullptr;
}

}  // namespace notolibra
