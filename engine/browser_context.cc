// Copyright 2026 The Notolibra Authors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "notolibra/engine/browser_context.h"

#include <vector>

#include "base/files/file_util.h"
#include "base/files/important_file_writer.h"
#include "base/functional/bind.h"
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/task/thread_pool.h"
#include "base/values.h"
#include "components/client_hints/browser/in_memory_client_hints_controller_delegate.h"
#include "components/embedder_support/user_agent_utils.h"
#include "base/strings/string_util.h"
#include "content/public/browser/download_manager.h"
#include "content/public/browser/permission_request_description.h"
#include "content/public/browser/permission_result.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/render_process_host.h"
#include "content/public/browser/weak_document_ptr.h"
#include "content/public/browser/web_contents.h"
#include "content/public/browser/zoom_level_delegate.h"
#include "net/cert/x509_certificate.h"
#include "notolibra/engine/download_delegate.h"
#include "notolibra/engine/engine.h"
#include "notolibra/engine/tab.h"
#include "third_party/blink/public/common/permissions/permission_utils.h"
#include "url/origin.h"

namespace notolibra {

PermissionManager::PermissionManager(const base::FilePath& storage_path,
                                     const std::string& initial_json)
    : storage_path_(storage_path),
      io_task_runner_(base::ThreadPool::CreateSequencedTaskRunner(
          {base::MayBlock(), base::TaskPriority::BEST_EFFORT,
           base::TaskShutdownBehavior::BLOCK_SHUTDOWN})) {
  LoadFromJson(initial_json);
}

PermissionManager::~PermissionManager() = default;

// static
content::PermissionStatus PermissionManager::DefaultStatus(
    blink::PermissionType type) {
  switch (type) {
    // Auto-granted by default in desktop Chrome (low-risk capabilities).
    case blink::PermissionType::CLIPBOARD_SANITIZED_WRITE:
    case blink::PermissionType::WAKE_LOCK_SCREEN:
    case blink::PermissionType::POINTER_LOCK:
    case blink::PermissionType::SENSORS:
    case blink::PermissionType::MIDI:
    case blink::PermissionType::BACKGROUND_SYNC:
    case blink::PermissionType::BACKGROUND_FETCH:
    case blink::PermissionType::PROTECTED_MEDIA_IDENTIFIER:
    case blink::PermissionType::PERSISTENT_STORAGE:
      return content::PermissionStatus::GRANTED;

    // Auto-denied by default in desktop Chrome (no prompt UI).
    case blink::PermissionType::WAKE_LOCK_SYSTEM:
    case blink::PermissionType::PERIODIC_BACKGROUND_SYNC:
    case blink::PermissionType::AUTOMATIC_FULLSCREEN:
      return content::PermissionStatus::DENIED;

    // Prompt the user via NE_UI_PERMISSION (never auto-granted).
    case blink::PermissionType::STORAGE_ACCESS_GRANT:
    case blink::PermissionType::TOP_LEVEL_STORAGE_ACCESS:
    case blink::PermissionType::KEYBOARD_LOCK:
    case blink::PermissionType::PAYMENT_HANDLER:
    case blink::PermissionType::AUDIO_CAPTURE:
    case blink::PermissionType::VIDEO_CAPTURE:
    case blink::PermissionType::CAMERA_PAN_TILT_ZOOM:
    case blink::PermissionType::GEOLOCATION:
    case blink::PermissionType::GEOLOCATION_APPROXIMATE:
    case blink::PermissionType::NOTIFICATIONS:
    case blink::PermissionType::CLIPBOARD_READ_WRITE:
    case blink::PermissionType::MIDI_SYSEX:
    case blink::PermissionType::IDLE_DETECTION:
    case blink::PermissionType::WINDOW_MANAGEMENT:
    case blink::PermissionType::LOCAL_FONTS:
    case blink::PermissionType::DISPLAY_CAPTURE:
    case blink::PermissionType::CAPTURED_SURFACE_CONTROL:
    case blink::PermissionType::SPEAKER_SELECTION:
    case blink::PermissionType::LOCAL_NETWORK_ACCESS:
    case blink::PermissionType::LOCAL_NETWORK:
    case blink::PermissionType::LOOPBACK_NETWORK:
    case blink::PermissionType::NFC:
    case blink::PermissionType::VR:
    case blink::PermissionType::AR:
    case blink::PermissionType::HAND_TRACKING:
    case blink::PermissionType::SMART_CARD:
    case blink::PermissionType::WEB_PRINTING:
    case blink::PermissionType::WEB_APP_INSTALLATION:
      return content::PermissionStatus::ASK;

    case blink::PermissionType::NUM:
      return content::PermissionStatus::DENIED;
  }
}

content::PermissionStatus PermissionManager::Lookup(
    blink::PermissionType type,
    const url::Origin& requesting_origin,
    const url::Origin& embedding_origin) const {
  if (!requesting_origin.opaque() && !embedding_origin.opaque()) {
    auto it = decided_.find({requesting_origin.Serialize(),
                             embedding_origin.Serialize(),
                             static_cast<int>(type)});
    if (it != decided_.end()) {
      return it->second;
    }
  }
  return DefaultStatus(type);
}

bool PermissionManager::IsExternalProtocolAllowed(
    const url::Origin& origin,
    const std::string& scheme) const {
  if (origin.opaque() || scheme.empty()) {
    return false;
  }
  return allowed_protocols_.contains(
      {origin.Serialize(), base::ToLowerASCII(scheme)});
}

void PermissionManager::AllowExternalProtocol(const url::Origin& origin,
                                              const std::string& scheme) {
  if (origin.opaque() || scheme.empty()) {
    return;
  }
  auto [it, inserted] = allowed_protocols_.emplace(origin.Serialize(),
                                                   base::ToLowerASCII(scheme));
  if (inserted) {
    Save();
  }
}

void PermissionManager::LoadFromJson(const std::string& json) {
  if (json.empty()) {
    return;
  }
  std::optional<base::DictValue> root =
      base::JSONReader::ReadDict(json, base::JSON_PARSE_RFC);
  if (!root) {
    return;
  }
  std::map<std::string, blink::PermissionType> by_name;
  for (blink::PermissionType type : blink::GetAllPermissionTypes()) {
    by_name.emplace(blink::GetPermissionString(type), type);
  }
  for (const auto [origin_key, value] : *root) {
    const base::DictValue* perms = value.GetIfDict();
    if (!perms || origin_key.empty() || origin_key == "null") {
      continue;
    }
    std::string req_str = origin_key;
    std::string emb_str = origin_key;
    const size_t sep = origin_key.find('|');
    if (sep != std::string::npos) {
      req_str = origin_key.substr(0, sep);
      emb_str = origin_key.substr(sep + 1);
      if (req_str.empty() || emb_str.empty() || req_str == "null" ||
          emb_str == "null") {
        continue;
      }
    }
    for (const auto [name, status_val] : *perms) {
      const std::string* status_str = status_val.GetIfString();
      if (!status_str) {
        continue;
      }
      if (base::StartsWith(name, "protocol:", base::CompareCase::SENSITIVE)) {
        std::string scheme = base::ToLowerASCII(name.substr(9));
        if (!scheme.empty() && sep == std::string::npos &&
            *status_str == "granted") {
          allowed_protocols_.emplace(req_str, std::move(scheme));
        }
        continue;
      }
      auto it = by_name.find(name);
      if (it == by_name.end()) {
        continue;
      }
      if (*status_str == "granted") {
        decided_[{req_str, emb_str, static_cast<int>(it->second)}] =
            content::PermissionStatus::GRANTED;
      } else if (*status_str == "denied") {
        decided_[{req_str, emb_str, static_cast<int>(it->second)}] =
            content::PermissionStatus::DENIED;
      }
    }
  }
}

void PermissionManager::Save() const {
  if (storage_path_.empty() || !io_task_runner_) {
    return;
  }
  base::DictValue root;
  for (const auto& [key, status] : decided_) {
    const char* value =
        status == content::PermissionStatus::GRANTED  ? "granted"
        : status == content::PermissionStatus::DENIED ? "denied"
                                                      : nullptr;
    if (!value) {
      continue;
    }
    const std::string& req_str = std::get<0>(key);
    const std::string& emb_str = std::get<1>(key);
    auto type = static_cast<blink::PermissionType>(std::get<2>(key));
    const std::string dict_key =
        (req_str == emb_str) ? req_str : (req_str + "|" + emb_str);
    base::DictValue* origin_dict = root.FindDict(dict_key);
    if (!origin_dict) {
      origin_dict = root.EnsureDict(dict_key);
    }
    origin_dict->Set(blink::GetPermissionString(type), value);
  }
  for (const auto& [origin_str, scheme] : allowed_protocols_) {
    base::DictValue* origin_dict = root.FindDict(origin_str);
    if (!origin_dict) {
      origin_dict = root.EnsureDict(origin_str);
    }
    origin_dict->Set("protocol:" + scheme, "granted");
  }
  std::optional<std::string> json =
      base::WriteJsonWithOptions(root, base::OPTIONS_PRETTY_PRINT);
  if (!json) {
    return;
  }
  io_task_runner_->PostTask(
      FROM_HERE,
      base::BindOnce(
          [](base::FilePath path, std::string data) {
            base::ImportantFileWriter::WriteFileAtomically(path, data);
          },
          storage_path_, std::move(*json)));
}

void PermissionManager::RequestPermissionsFromCurrentDocument(
    content::RenderFrameHost* render_frame_host,
    const content::PermissionRequestDescription& request_description,
    base::OnceCallback<void(const std::vector<content::PermissionResult>&)>
        callback) {
  if (!render_frame_host || !render_frame_host->IsActive() ||
      render_frame_host->IsNestedWithinFencedFrame()) {
    std::vector<content::PermissionResult> denied(
        request_description.permissions.size(),
        content::PermissionResult(content::PermissionStatus::DENIED));
    std::move(callback).Run(denied);
    return;
  }
  const url::Origin requesting_origin =
      render_frame_host->GetLastCommittedOrigin();
  const url::Origin embedding_origin =
      render_frame_host->GetMainFrame()->GetLastCommittedOrigin();
  std::vector<blink::PermissionType> types;
  std::vector<std::string> names;
  bool all_decided = true;
  for (const auto& descriptor : request_description.permissions) {
    blink::PermissionType type =
        blink::PermissionDescriptorToPermissionType(descriptor);
    types.push_back(type);
    if (Lookup(type, requesting_origin, embedding_origin) ==
        content::PermissionStatus::ASK) {
      all_decided = false;
      names.push_back(blink::GetPermissionString(type));
    }
  }
  auto results_for = [this, types, requesting_origin, embedding_origin](
                         bool accept, bool remember) {
    std::vector<content::PermissionResult> results;
    bool changed = false;
    for (blink::PermissionType type : types) {
      content::PermissionStatus status =
          Lookup(type, requesting_origin, embedding_origin);
      if (status == content::PermissionStatus::ASK) {
        status = accept ? content::PermissionStatus::GRANTED
                        : content::PermissionStatus::DENIED;
        if (remember && !requesting_origin.opaque() &&
            !embedding_origin.opaque()) {
          decided_[{requesting_origin.Serialize(), embedding_origin.Serialize(),
                    static_cast<int>(type)}] = status;
          changed = true;
        }
      }
      results.emplace_back(status);
    }
    if (changed) {
      Save();
    }
    return results;
  };
  if (all_decided) {
    std::move(callback).Run(results_for(false, false));
    return;
  }

  content::WebContents* contents =
      content::WebContents::FromRenderFrameHost(render_frame_host);
  Tab* tab = Tab::FromWebContents(contents);
  std::string origin_text = requesting_origin.Serialize();
  std::string embed_text =
      requesting_origin == embedding_origin ? std::string()
                                            : embedding_origin.Serialize();
  std::string detail = base::JoinString(names, ",");
  ne_ui_request request = {sizeof(ne_ui_request)};
  request.kind = NE_UI_PERMISSION;
  request.tab = tab ? tab->handle() : nullptr;
  request.origin = {origin_text.data(), origin_text.size()};
  request.detail = {detail.data(), detail.size()};
  if (!embed_text.empty()) {
    request.url = {embed_text.data(), embed_text.size()};
  }
  content::WeakDocumentPtr weak_doc = render_frame_host->GetWeakDocumentPtr();
  GetEngine()->SendUiRequest(
      request, tab,
      base::BindOnce(
          [](base::WeakPtr<PermissionManager> self,
             content::WeakDocumentPtr weak_doc, url::Origin requesting_origin,
             url::Origin embedding_origin, decltype(results_for) results_for,
             base::OnceCallback<void(
                 const std::vector<content::PermissionResult>&)> callback,
             const ne_ui_response* response) {
            if (!self) {
              return;
            }
            content::RenderFrameHost* rfh = weak_doc.AsRenderFrameHostIfValid();
            const bool still_valid =
                rfh && rfh->IsActive() &&
                rfh->GetLastCommittedOrigin() == requesting_origin &&
                rfh->GetMainFrame()->GetLastCommittedOrigin() ==
                    embedding_origin;
            bool accept = still_valid && response && response->accept;
            bool remember = still_valid && response && response->remember;
            std::move(callback).Run(results_for(accept, remember));
          },
          weak_factory_.GetWeakPtr(), weak_doc, requesting_origin,
          embedding_origin, std::move(results_for), std::move(callback)));
}

content::PermissionStatus PermissionManager::GetPermissionStatus(
    const blink::mojom::PermissionDescriptorPtr& permission,
    const GURL& requesting_origin,
    const GURL& embedding_origin) {
  return Lookup(blink::PermissionDescriptorToPermissionType(permission),
                url::Origin::Create(requesting_origin),
                url::Origin::Create(embedding_origin));
}

content::PermissionResult
PermissionManager::GetPermissionResultForOriginWithoutContext(
    const blink::mojom::PermissionDescriptorPtr& permission_descriptor,
    const url::Origin& requesting_origin,
    const url::Origin& embedding_origin) {
  return content::PermissionResult(Lookup(
      blink::PermissionDescriptorToPermissionType(permission_descriptor),
      requesting_origin, embedding_origin));
}

content::PermissionResult
PermissionManager::GetPermissionResultForCurrentDocument(
    const blink::mojom::PermissionDescriptorPtr& permission_descriptor,
    content::RenderFrameHost* render_frame_host,
    bool should_include_device_status) {
  if (!render_frame_host) {
    return content::PermissionResult(content::PermissionStatus::DENIED);
  }
  return content::PermissionResult(Lookup(
      blink::PermissionDescriptorToPermissionType(permission_descriptor),
      render_frame_host->GetLastCommittedOrigin(),
      render_frame_host->GetMainFrame()->GetLastCommittedOrigin()));
}

content::PermissionResult PermissionManager::GetPermissionResultForWorker(
    const blink::mojom::PermissionDescriptorPtr& permission_descriptor,
    content::RenderProcessHost* render_process_host,
    const GURL& worker_origin) {
  const url::Origin origin = url::Origin::Create(worker_origin);
  return content::PermissionResult(Lookup(
      blink::PermissionDescriptorToPermissionType(permission_descriptor),
      origin, origin));
}

content::PermissionResult
PermissionManager::GetPermissionResultForEmbeddedRequester(
    const blink::mojom::PermissionDescriptorPtr& permission_descriptor,
    content::RenderFrameHost* render_frame_host,
    const url::Origin& requesting_origin) {
  if (!render_frame_host) {
    return content::PermissionResult(content::PermissionStatus::DENIED);
  }
  return content::PermissionResult(Lookup(
      blink::PermissionDescriptorToPermissionType(permission_descriptor),
      requesting_origin,
      render_frame_host->GetMainFrame()->GetLastCommittedOrigin()));
}

void PermissionManager::ResetPermission(blink::PermissionType permission,
                                        const GURL& requesting_origin,
                                        const GURL& embedding_origin) {
  if (decided_.erase({url::Origin::Create(requesting_origin).Serialize(),
                      url::Origin::Create(embedding_origin).Serialize(),
                      static_cast<int>(permission)}) > 0) {
    Save();
  }
}

SslHostState::SslHostState() = default;
SslHostState::~SslHostState() = default;

namespace {
std::string Fingerprint(const net::X509Certificate& cert) {
  net::SHA256HashValue hash = cert.CalculateChainFingerprint256();
  return std::string(reinterpret_cast<const char*>(hash.data()), hash.size());
}
}  // namespace

void SslHostState::AllowCert(const std::string& host,
                             const net::X509Certificate& cert,
                             net::Error error,
                             content::StoragePartition* storage_partition) {
  allowed_.insert({host, Fingerprint(cert), error});
}

void SslHostState::Clear(
    base::RepeatingCallback<bool(const std::string&)> host_filter) {
  auto matches = [&](const std::string& host) {
    return host_filter.is_null() || host_filter.Run(host);
  };
  std::erase_if(allowed_, [&](const auto& entry) {
    return matches(std::get<0>(entry));
  });
  std::erase_if(http_allowed_, matches);
}

content::SSLHostStateDelegate::CertJudgment SslHostState::QueryPolicy(
    const std::string& host,
    const net::X509Certificate& cert,
    net::Error error,
    content::StoragePartition* storage_partition) {
  return allowed_.contains({host, Fingerprint(cert), error}) ? ALLOWED
                                                             : DENIED;
}

void SslHostState::HostRanInsecureContent(const std::string& host,
                                          InsecureContentType content_type) {
  insecure_content_.insert({host, static_cast<int>(content_type)});
}

bool SslHostState::DidHostRunInsecureContent(const std::string& host,
                                             InsecureContentType content_type) {
  return insecure_content_.contains({host, static_cast<int>(content_type)});
}

void SslHostState::AllowHttpForHost(
    const std::string& host,
    content::StoragePartition* storage_partition) {
  http_allowed_.insert(host);
}

bool SslHostState::IsHttpAllowedForHost(
    const std::string& host,
    content::StoragePartition* storage_partition) {
  return http_allowed_.contains(host);
}

void SslHostState::RevokeUserAllowExceptions(const std::string& host) {
  std::erase_if(allowed_,
                [&](const auto& entry) { return std::get<0>(entry) == host; });
  http_allowed_.erase(host);
}

void SslHostState::SetHttpsEnforcementForHost(
    const std::string& host,
    bool enforce,
    content::StoragePartition* storage_partition) {
  if (enforce) {
    https_enforced_.insert(host);
  } else {
    https_enforced_.erase(host);
  }
}

bool SslHostState::IsHttpsEnforcedForUrl(
    const GURL& url,
    content::StoragePartition* storage_partition) {
  return https_enforced_.contains(url.GetHost());
}

bool SslHostState::HasAllowException(
    const std::string& host,
    content::StoragePartition* storage_partition) {
  return http_allowed_.contains(host) ||
         std::any_of(allowed_.begin(), allowed_.end(), [&](const auto& entry) {
           return std::get<0>(entry) == host;
         });
}

bool SslHostState::HasAllowExceptionForAnyHost(
    content::StoragePartition* storage_partition) {
  return !allowed_.empty() || !http_allowed_.empty();
}

NotificationService::NotificationService() = default;
NotificationService::~NotificationService() = default;

void NotificationService::DisplayNotification(
    const std::string& notification_id,
    const GURL& origin,
    const GURL& document_url,
    const blink::PlatformNotificationData& notification_data,
    const blink::NotificationResources& notification_resources) {}

void NotificationService::DisplayPersistentNotification(
    const std::string& notification_id,
    const GURL& service_worker_origin,
    const GURL& origin,
    const blink::PlatformNotificationData& notification_data,
    const blink::NotificationResources& notification_resources) {}

void NotificationService::CloseNotification(
    const std::string& notification_id) {}

void NotificationService::ClosePersistentNotification(
    const std::string& notification_id) {}

void NotificationService::GetDisplayedNotifications(
    DisplayedNotificationsCallback callback) {
  std::move(callback).Run({}, /*supports_synchronization=*/true);
}

void NotificationService::GetDisplayedNotificationsForOrigin(
    const GURL& origin,
    DisplayedNotificationsCallback callback) {
  std::move(callback).Run({}, /*supports_synchronization=*/true);
}

void NotificationService::ScheduleTrigger(base::Time timestamp) {}

base::Time NotificationService::ReadNextTriggerTimestamp() {
  return base::Time::Max();
}

int64_t NotificationService::ReadNextPersistentNotificationId() {
  return next_persistent_id_++;
}

void NotificationService::RecordNotificationUkmEvent(
    const content::NotificationDatabaseData& data) {}

// ne_app_init() or ne_profile_open() creates the directory before IO is
// disallowed here; off-the-record profiles stay strictly in memory.
BrowserContext::BrowserContext(
    const base::FilePath& path,
    bool off_the_record,
    network::NetworkQualityTracker* network_quality_tracker,
    const std::string& initial_permissions_json)
    : path_(path),
      off_the_record_(off_the_record),
      initial_permissions_json_(off_the_record ? std::string()
                                               : initial_permissions_json),
      notification_service_(std::make_unique<NotificationService>()),
      client_hints_(
          std::make_unique<client_hints::InMemoryClientHintsControllerDelegate>(
              network_quality_tracker,
              base::BindRepeating([](const GURL&) { return true; }),
              embedder_support::GetUserAgentMetadata())) {}

BrowserContext::~BrowserContext() {
  weak_factory_.InvalidateWeakPtrs();
  // The download manager calls its delegate as it shuts down, which the
  // base class's destructor would do after download_delegate_ is gone.
  if (download_delegate_) {
    GetDownloadManager()->Shutdown();
    download_delegate_->Shutdown();
  }
  NotifyWillBeDestroyed();
  ShutdownStoragePartitions();
}

std::unique_ptr<content::ZoomLevelDelegate>
BrowserContext::CreateZoomLevelDelegate(const base::FilePath& partition_path) {
  return nullptr;
}

base::FilePath BrowserContext::GetPath() const {
  return path_;
}

bool BrowserContext::IsOffTheRecord() {
  return off_the_record_;
}

content::DownloadManagerDelegate* BrowserContext::GetDownloadManagerDelegate() {
  if (!download_delegate_) {
    download_delegate_ = std::make_unique<DownloadDelegate>(this);
  }
  return download_delegate_.get();
}

void BrowserContext::CancelDownload(uint32_t id) {
  if (download_delegate_) {
    download_delegate_->Cancel(id);
  }
}

content::BrowserPluginGuestManager* BrowserContext::GetGuestManager() {
  return nullptr;
}

storage::SpecialStoragePolicy* BrowserContext::GetSpecialStoragePolicy() {
  return nullptr;
}

content::PlatformNotificationService*
BrowserContext::GetPlatformNotificationService() {
  return notification_service_.get();
}

content::PushMessagingService* BrowserContext::GetPushMessagingService() {
  return nullptr;
}

content::StorageNotificationService*
BrowserContext::GetStorageNotificationService() {
  return nullptr;
}

content::SSLHostStateDelegate* BrowserContext::GetSSLHostStateDelegate() {
  if (!ssl_host_state_) {
    ssl_host_state_ = std::make_unique<SslHostState>();
  }
  return ssl_host_state_.get();
}

content::PermissionControllerDelegate*
BrowserContext::GetPermissionControllerDelegate() {
  if (!permission_manager_) {
    if (off_the_record_) {
      permission_manager_ =
          std::make_unique<PermissionManager>(base::FilePath(), std::string());
    } else {
      permission_manager_ = std::make_unique<PermissionManager>(
          path_.Append(FILE_PATH_LITERAL("Permissions.json")),
          initial_permissions_json_);
    }
  }
  return permission_manager_.get();
}

content::ReduceAcceptLanguageControllerDelegate*
BrowserContext::GetReduceAcceptLanguageControllerDelegate() {
  return nullptr;
}

content::ClientHintsControllerDelegate*
BrowserContext::GetClientHintsControllerDelegate() {
  return client_hints_.get();
}

content::BackgroundFetchDelegate* BrowserContext::GetBackgroundFetchDelegate() {
  return nullptr;
}

content::BackgroundSyncController*
BrowserContext::GetBackgroundSyncController() {
  return nullptr;
}

content::BrowsingDataRemoverDelegate*
BrowserContext::GetBrowsingDataRemoverDelegate() {
  return nullptr;
}

}  // namespace notolibra
