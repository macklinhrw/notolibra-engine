// Copyright 2026 The Notolibra Authors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "notolibra/engine/request_filter.h"

#include <algorithm>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "base/functional/bind.h"
#include "base/memory/weak_ptr.h"
#include "base/no_destructor.h"
#include "base/strings/string_util.h"
#include "base/synchronization/lock.h"
#include "content/public/browser/browser_task_traits.h"
#include "content/public/browser/browser_thread.h"
#include "content/public/browser/navigation_handle.h"
#include "content/public/browser/navigation_throttle.h"
#include "content/public/browser/navigation_throttle_registry.h"
#include "mojo/public/cpp/bindings/receiver_set.h"
#include "mojo/public/cpp/bindings/remote.h"
#include "mojo/public/cpp/bindings/self_owned_receiver.h"
#include "mojo/public/cpp/system/data_pipe.h"
#include "net/base/net_errors.h"
#include "net/http/http_response_headers.h"
#include "net/http/http_util.h"
#include "net/http/http_version.h"
#include "services/network/public/cpp/resource_request.h"
#include "services/network/public/cpp/url_loader_completion_status.h"
#include "services/network/public/mojom/early_hints.mojom.h"
#include "services/network/public/mojom/fetch_api.mojom-shared.h"
#include "services/network/public/mojom/url_loader.mojom.h"
#include "services/network/public/mojom/url_loader_factory.mojom.h"
#include "services/network/public/mojom/url_response_head.mojom.h"

namespace notolibra {

namespace {

constexpr size_t kMaxFilterBodySize = 16 * 1024 * 1024;

base::Lock& FilterLock() {
  static base::NoDestructor<base::Lock> lock;
  return *lock;
}

ne_request_filter_fn g_filter GUARDED_BY(FilterLock()) = nullptr;
void* g_filter_data GUARDED_BY(FilterLock()) = nullptr;

std::string SanitizeMimeType(const std::string& raw) {
  if (!raw.empty() && raw.find('\0') == std::string::npos &&
      net::HttpUtil::IsValidHeaderValue(raw)) {
    return raw;
  }
  return "application/octet-stream";
}

// adblock-rust's name for a request's kind (cef_host.rs's request_type).
const char* ResourceType(const network::ResourceRequest& request) {
  using network::mojom::RequestDestination;
  switch (request.destination) {
    case RequestDestination::kDocument:
      return "document";
    case RequestDestination::kIframe:
    case RequestDestination::kFrame:
    case RequestDestination::kFencedframe:
      return "sub_frame";
    case RequestDestination::kStyle:
    case RequestDestination::kXslt:
      return "stylesheet";
    case RequestDestination::kScript:
    case RequestDestination::kWorker:
    case RequestDestination::kSharedWorker:
    case RequestDestination::kServiceWorker:
    case RequestDestination::kAudioWorklet:
    case RequestDestination::kPaintWorklet:
      return "script";
    case RequestDestination::kImage:
      return "image";
    case RequestDestination::kFont:
      return "font";
    case RequestDestination::kObject:
    case RequestDestination::kEmbed:
      return "object";
    case RequestDestination::kAudio:
    case RequestDestination::kVideo:
    case RequestDestination::kTrack:
      return "media";
    case RequestDestination::kReport:
      return "csp_report";
    case RequestDestination::kEmpty:
      // fetch() and XMLHttpRequest; pings are keepalive requests.
      return request.keepalive ? "ping" : "xhr";
    default:
      return "other";
  }
}

// A loader that does nothing, for requests answered without the network
// (its client has its answer already).
class NoopLoader : public network::mojom::URLLoader {
 public:
  void FollowRedirect(network::HttpRequestHeadersUpdateParams headers_update_params,
                      const std::optional<GURL>& new_url) override {}
  void SetPriority(net::RequestPriority priority,
                   int32_t intra_priority_value) override {}
};

// Answers a request with a stand-in body (uBlock Origin's redirect files).
void Respond(mojo::PendingReceiver<network::mojom::URLLoader> loader,
             mojo::PendingRemote<network::mojom::URLLoaderClient> client_remote,
             const std::string& mime_type,
             const std::string& body) {
  mojo::Remote<network::mojom::URLLoaderClient> client(std::move(client_remote));
  if (body.size() > kMaxFilterBodySize) {
    client->OnComplete(network::URLLoaderCompletionStatus(net::ERR_FAILED));
    return;
  }
  const std::string safe_mime = SanitizeMimeType(mime_type);
  auto head = network::mojom::URLResponseHead::New();
  head->headers =
      net::HttpResponseHeaders::Builder(net::HttpVersion(1, 1), "200 OK")
          .AddHeader("Content-Type", safe_mime)
          .AddHeader("Access-Control-Allow-Origin", "*")
          .Build();
  head->mime_type = safe_mime;
  head->content_length = body.size();
  mojo::ScopedDataPipeProducerHandle producer;
  mojo::ScopedDataPipeConsumerHandle consumer;
  MojoCreateDataPipeOptions options = {
      sizeof(options), MOJO_CREATE_DATA_PIPE_FLAG_NONE, 1,
      static_cast<uint32_t>(std::max<size_t>(body.size(), 1))};
  if (mojo::CreateDataPipe(&options, producer, consumer) != MOJO_RESULT_OK) {
    client->OnComplete(network::URLLoaderCompletionStatus(net::ERR_FAILED));
    return;
  }
  if (!body.empty()) {
    size_t written = 0;
    if (producer->WriteData(base::as_byte_span(body),
                            MOJO_WRITE_DATA_FLAG_ALL_OR_NONE,
                            written) != MOJO_RESULT_OK ||
        written != body.size()) {
      client->OnComplete(network::URLLoaderCompletionStatus(net::ERR_FAILED));
      return;
    }
  }
  producer.reset();
  client->OnReceiveResponse(std::move(head), std::move(consumer), std::nullopt);
  network::URLLoaderCompletionStatus status(net::OK);
  status.decoded_body_length = base::ByteSize(body.size());
  status.encoded_data_length = base::ByteSize(body.size());
  client->OnComplete(status);
  mojo::MakeSelfOwnedReceiver(std::make_unique<NoopLoader>(), std::move(loader));
}

// The proxy, on the IO thread. It lives while any of its receivers does.
class FilterFactory : public network::mojom::URLLoaderFactory {
 public:
  static void Create(
      uint64_t tab_id,
      mojo::PendingReceiver<network::mojom::URLLoaderFactory> receiver,
      mojo::PendingRemote<network::mojom::URLLoaderFactory> target) {
    new FilterFactory(tab_id, std::move(receiver), std::move(target));
  }

  void CreateLoaderAndStart(
      mojo::PendingReceiver<network::mojom::URLLoader> loader,
      int32_t request_id,
      uint32_t options,
      const network::ResourceRequest& request,
      mojo::PendingRemote<network::mojom::URLLoaderClient> client,
      const net::MutableNetworkTrafficAnnotationTag& traffic_annotation)
      override {
    const char* type = ResourceType(request);
    // Document checks run separately on navigation, including redirects.
    if (std::string_view(type) != "document") {
      int32_t decision = NE_FILTER_ALLOW;
      std::string mime;
      std::string body;
      {
        base::AutoLock lock(FilterLock());
        if (g_filter) {
          std::string url = request.url.spec();
          std::string initiator =
              request.request_initiator ? request.request_initiator->Serialize()
                                        : std::string();
          if (initiator == "null") {
            initiator.clear();
          }
          std::string method = base::ToUpperASCII(request.method);
          ne_request_info info = {sizeof(ne_request_info)};
          info.tab_id = tab_id_;
          info.url = {url.data(), url.size()};
          info.initiator = {initiator.data(), initiator.size()};
          info.resource_type = {type, strlen(type)};
          info.method = {method.data(), method.size()};
          ne_filter_response response = {sizeof(ne_filter_response)};
          decision = g_filter(g_filter_data, &info, &response);
          if (decision == NE_FILTER_RESPOND) {
            mime = response.mime_type.data
                       ? std::string(response.mime_type.data,
                                     response.mime_type.length)
                       : "application/octet-stream";
            if (response.body && response.body_size <= kMaxFilterBodySize) {
              // SAFETY: the filter's body is body_size bytes, valid while
              // FilterLock() is held.
              body.assign(reinterpret_cast<const char*>(response.body),
                          response.body_size);
            } else if (response.body &&
                       response.body_size > kMaxFilterBodySize) {
              decision = NE_FILTER_BLOCK;
            }
          }
        }
      }
      if (decision == NE_FILTER_BLOCK) {
        mojo::Remote<network::mojom::URLLoaderClient>(std::move(client))
            ->OnComplete(network::URLLoaderCompletionStatus(
                net::ERR_BLOCKED_BY_CLIENT));
        return;
      }
      if (decision == NE_FILTER_RESPOND) {
        Respond(std::move(loader), std::move(client), mime, body);
        return;
      }
    }
    target_->CreateLoaderAndStart(std::move(loader), request_id, options,
                                  request, std::move(client),
                                  traffic_annotation);
  }

  void Clone(mojo::PendingReceiver<network::mojom::URLLoaderFactory> receiver)
      override {
    receivers_.Add(this, std::move(receiver));
  }

 private:
  FilterFactory(uint64_t tab_id,
                mojo::PendingReceiver<network::mojom::URLLoaderFactory> receiver,
                mojo::PendingRemote<network::mojom::URLLoaderFactory> target)
      : tab_id_(tab_id), target_(std::move(target)) {
    receivers_.Add(this, std::move(receiver));
    receivers_.set_disconnect_handler(base::BindRepeating(
        &FilterFactory::OnDisconnect, base::Unretained(this)));
    target_.set_disconnect_handler(base::BindOnce(
        &FilterFactory::OnTargetDisconnect, base::Unretained(this)));
  }

  void OnDisconnect() {
    if (receivers_.empty()) {
      delete this;
    }
  }

  void OnTargetDisconnect() { delete this; }

  const uint64_t tab_id_;
  mojo::ReceiverSet<network::mojom::URLLoaderFactory> receivers_;
  mojo::Remote<network::mojom::URLLoaderFactory> target_;
};

class DocumentFilter final : public content::NavigationThrottle {
 public:
  using NavigationThrottle::NavigationThrottle;
  const char* GetNameForLogging() override { return "DocumentFilter"; }
  ThrottleCheckResult WillStartRequest() override {
    if (!BlockDocument(navigation_handle()->GetURL())) {
      return PROCEED;
    }
    // Static error page. Never echo the destination or inject a filter response.
    return {BLOCK_REQUEST, net::ERR_BLOCKED_BY_CLIENT,
            "<!doctype html><meta charset=utf-8>"
            "<meta http-equiv=Content-Security-Policy content=\"default-src 'none'\">"
            "<title>Page blocked</title><h1>Page blocked</h1>"
            "<p>This address matched a rule in the uBlock Origin badware list. "
            "Go back to the previous page.</p>"};
  }
  ThrottleCheckResult WillRedirectRequest() override { return WillStartRequest(); }
};

}  // namespace

void InstallDocumentFilter(content::NavigationThrottleRegistry& registry) {
  if (registry.GetNavigationHandle().IsInMainFrame() && HasRequestFilter()) {
    registry.AddThrottle(std::make_unique<DocumentFilter>(registry));
  }
}

bool BlockDocument(const GURL& url) {
  if (!url.SchemeIsHTTPOrHTTPS()) {
    return false;
  }
  base::AutoLock lock(FilterLock());
  if (!g_filter) {
    return false;
  }
  ne_request_info info = {sizeof(ne_request_info)};
  info.url = {url.spec().data(), url.spec().size()};
  info.resource_type = {"document", 8};
  info.method = {"GET", 3};
  ne_filter_response ignored = {sizeof(ne_filter_response)};
  return g_filter(g_filter_data, &info, &ignored) == NE_FILTER_BLOCK;
}

void SetRequestFilter(ne_request_filter_fn fn, void* user_data) {
  base::AutoLock lock(FilterLock());
  g_filter = fn;
  g_filter_data = user_data;
}

bool HasRequestFilter() {
  base::AutoLock lock(FilterLock());
  return g_filter != nullptr;
}

void InstallRequestFilter(network::URLLoaderFactoryBuilder& factory_builder,
                          uint64_t tab_id) {
  auto [receiver, target] = factory_builder.Append();
  content::GetIOThreadTaskRunner({})->PostTask(
      FROM_HERE, base::BindOnce(&FilterFactory::Create, tab_id,
                                std::move(receiver), std::move(target)));
}

}  // namespace notolibra
