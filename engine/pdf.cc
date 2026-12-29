// Copyright 2026 The Notolibra Authors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "notolibra/engine/pdf.h"

#include <tuple>
#include <utility>
#include <vector>

#include "base/byte_size.h"
#include "base/containers/span.h"
#include "base/files/file.h"
#include "base/files/file_util.h"
#include "base/functional/bind.h"
#include "base/logging.h"
#include "base/strings/string_util.h"
#include "base/task/thread_pool.h"
#include "content/public/browser/download_utils.h"
#include "content/public/browser/web_contents.h"
#include "net/base/filename_util.h"
#include "net/base/net_errors.h"
#include "net/http/http_response_headers.h"
#include "notolibra/engine/engine.h"
#include "notolibra/engine/quarantine_mac.h"
#include "notolibra/engine/tab.h"
#include "services/network/public/cpp/resource_request.h"
#include "services/network/public/cpp/url_loader_completion_status.h"
#include "services/network/public/mojom/content_security_policy.mojom.h"
#include "services/network/public/mojom/fetch_api.mojom-shared.h"
#include "services/network/public/mojom/parsed_headers.mojom.h"
#include "services/network/public/mojom/url_response_head.mojom.h"
#include "services/network/public/mojom/web_sandbox_flags.mojom.h"

namespace notolibra {

namespace {

constexpr char kPdfMimeType[] = "application/pdf";
// Progress reaches the app at most this often.
constexpr base::TimeDelta kProgressInterval = base::Milliseconds(100);
// Cap embedded PDF URLs and saved PDF sizes to prevent browser DoS / disk fill.
constexpr size_t kMaxPdfUrlLength = 8192;
constexpr int64_t kMaxPdfBytes = 256LL * 1024 * 1024;
constexpr int64_t kMaxPdfInFlightBytes = 64LL * 1024 * 1024;

bool IsPdfResponse(const GURL& url, network::mojom::URLResponseHead* head) {
  if (head->mime_type == "text/pdf") {
    // An alias of application/pdf (Chrome's interceptor does the same).
    head->mime_type = kPdfMimeType;
  }
  if (head->mime_type != kPdfMimeType) {
    return false;
  }
  // A text/plain response sniffed as a PDF stays text, as in Chrome (its
  // viewer refuses HTTP(S) responses served as text/plain).
  std::string header_mime_type;
  if (url.SchemeIsHTTPOrHTTPS() && head->headers &&
      head->headers->GetMimeType(&header_mime_type) &&
      header_mime_type == "text/plain") {
    return false;
  }
  return true;
}

// The response's CSP would apply to the engine's synthetic document; preserve
// both `frame-ancestors` (who may frame the PDF) and `sandbox` (opaque origin
// isolation requested by the server), strip `Refresh`, and enforce a strict
// no-script policy on the synthetic placeholder HTML.
void PreserveSecurityHeadersForPdf(network::mojom::URLResponseHead* head) {
  if (head->headers) {
    head->headers->RemoveHeader("Content-Security-Policy");
    head->headers->RemoveHeader("Content-Security-Policy-Report-Only");
    head->headers->RemoveHeader("Refresh");
  }
  if (!head->parsed_headers) {
    if (head->headers) {
      head->headers->AddHeader(
          "Content-Security-Policy",
          "default-src 'none'; script-src 'none'; object-src 'none'; "
          "style-src 'unsafe-inline'; base-uri 'none'");
    }
    return;
  }
  std::vector<network::mojom::ContentSecurityPolicyPtr>& csp =
      head->parsed_headers->content_security_policy;
  std::vector<network::mojom::ContentSecurityPolicyPtr> kept;
  for (auto& policy : csp) {
    auto frame_ancestors = policy->directives.find(
        network::mojom::CSPDirectiveName::FrameAncestors);
    const bool has_frame_ancestors =
        frame_ancestors != policy->directives.end();
    const bool has_sandbox =
        policy->sandbox != network::mojom::WebSandboxFlags::kNone ||
        policy->raw_directives.contains(
            network::mojom::CSPDirectiveName::Sandbox);
    if (!has_frame_ancestors && !has_sandbox) {
      continue;
    }
    auto kept_policy = network::mojom::ContentSecurityPolicy::New();
    kept_policy->self_origin = std::move(policy->self_origin);
    kept_policy->header = std::move(policy->header);
    kept_policy->header->header_value = "";
    std::vector<std::string> parts;
    if (has_frame_ancestors) {
      kept_policy
          ->directives[network::mojom::CSPDirectiveName::FrameAncestors] =
          std::move(frame_ancestors->second);
      auto raw_fa = policy->raw_directives.find(
          network::mojom::CSPDirectiveName::FrameAncestors);
      if (raw_fa != policy->raw_directives.end()) {
        parts.push_back("frame-ancestors " + raw_fa->second);
        kept_policy
            ->raw_directives[network::mojom::CSPDirectiveName::FrameAncestors] =
            std::move(raw_fa->second);
      }
    }
    if (has_sandbox) {
      kept_policy->sandbox = policy->sandbox;
      auto raw_sb = policy->raw_directives.find(
          network::mojom::CSPDirectiveName::Sandbox);
      if (raw_sb != policy->raw_directives.end()) {
        parts.push_back(raw_sb->second.empty()
                            ? "sandbox"
                            : ("sandbox " + raw_sb->second));
        kept_policy->raw_directives[network::mojom::CSPDirectiveName::Sandbox] =
            std::move(raw_sb->second);
      } else {
        parts.push_back("sandbox");
      }
    }
    if (!parts.empty()) {
      kept_policy->header->header_value = base::JoinString(parts, "; ");
      if (head->headers) {
        head->headers->AddHeader(
            kept_policy->header->type ==
                    network::mojom::ContentSecurityPolicyType::kEnforce
                ? "Content-Security-Policy"
                : "Content-Security-Policy-Report-Only",
            kept_policy->header->header_value);
      }
    }
    kept.push_back(std::move(kept_policy));
  }
  csp.swap(kept);
  if (head->headers) {
    head->headers->AddHeader(
        "Content-Security-Policy",
        "default-src 'none'; script-src 'none'; object-src 'none'; "
        "style-src 'unsafe-inline'; base-uri 'none'");
  }
}

class PdfThrottle : public blink::URLLoaderThrottle {
 public:
  PdfThrottle(bool main_frame,
              content::FrameTreeNodeId frame_tree_node_id,
              int64_t navigation_id)
      : main_frame_(main_frame),
        frame_tree_node_id_(frame_tree_node_id),
        navigation_id_(navigation_id) {}

  const char* NameForLoggingWillProcessResponse() override {
    return "NotolibraPdfThrottle";
  }

  void WillProcessResponse(const GURL& response_url,
                           network::mojom::URLResponseHead* head,
                           bool* defer) override {
    if (!IsPdfResponse(response_url, head)) {
      return;
    }
    Engine* engine = GetEngine();
    content::WebContents* contents =
        content::WebContents::FromFrameTreeNodeId(frame_tree_node_id_);
    Tab* tab = contents ? Tab::FromWebContents(contents) : nullptr;
    if (!engine || engine->pdf_directory.empty() || !tab) {
      return;
    }
    // Content-Disposition: attachment still downloads, as in Chrome.
    if (content::download_utils::MustDownload(contents->GetBrowserContext(),
                                              response_url, head->headers.get(),
                                              head->mime_type)) {
      return;
    }
    if (contents->IsPrerenderedFrame(frame_tree_node_id_)) {
      delegate_->CancelWithError(net::ERR_BLOCKED_BY_CLIENT,
                                 "PDFs aren't prerendered");
      return;
    }
    std::string disposition;
    if (head->headers) {
      disposition =
          head->headers->GetNormalizedHeader("Content-Disposition")
              .value_or(std::string());
    }
    base::FilePath name = net::GenerateFileName(
        response_url, disposition, std::string(), std::string(), kPdfMimeType,
        "document");
    if (!base::EqualsCaseInsensitiveASCII(name.Extension(), ".pdf")) {
      name = name.AddExtensionASCII("pdf");
    }
    const std::string file_name = name.BaseName().value();

    if (response_url.spec().size() > kMaxPdfUrlLength) {
      delegate_->CancelWithError(net::ERR_INVALID_URL,
                                 "PDF URL exceeds maximum length");
      return;
    }
    const int64_t total = head->content_length;
    if (main_frame_ && total > kMaxPdfBytes) {
      delegate_->CancelWithError(net::ERR_FILE_TOO_BIG,
                                 "PDF exceeds maximum size");
      return;
    }

    const std::string payload =
        tab->PdfDocumentHtml(file_name, response_url, main_frame_);
    PreserveSecurityHeadersForPdf(head);

    // The engine's document replaces the body; the original stream is kept
    // (main frame) or dropped (a subframe's card).
    mojo::PendingRemote<network::mojom::URLLoader> new_loader;
    std::ignore = new_loader.InitWithNewPipeAndPassReceiver();
    mojo::Remote<network::mojom::URLLoaderClient> new_client;
    mojo::PendingReceiver<network::mojom::URLLoaderClient> new_client_receiver =
        new_client.BindNewPipeAndPassReceiver();
    mojo::ScopedDataPipeProducerHandle producer;
    mojo::ScopedDataPipeConsumerHandle body;
    if (mojo::CreateDataPipe(payload.size(), producer, body) !=
            MOJO_RESULT_OK ||
        producer->WriteAllData(base::as_byte_span(payload)) != MOJO_RESULT_OK) {
      delegate_->CancelWithError(net::ERR_INSUFFICIENT_RESOURCES,
                                 "Failed to allocate PDF placeholder pipe");
      return;
    }
    network::URLLoaderCompletionStatus status(net::OK);
    status.decoded_body_length = base::ByteSize(payload.size());
    new_client->OnComplete(status);

    mojo::PendingRemote<network::mojom::URLLoader> original_loader;
    mojo::PendingReceiver<network::mojom::URLLoaderClient> original_client;
    delegate_->InterceptResponse(std::move(new_loader),
                                 std::move(new_client_receiver),
                                 &original_loader, &original_client, &body);

    head->mime_type = "text/html";
    head->charset = "utf-8";
    // Not a download (its MIME type is no longer the PDF's anyway), and
    // the engine's markup may use inline style.
    head->intercepted_by_plugin = true;
    head->client_side_content_decoding_types.clear();

    if (main_frame_) {
      tab->StartPdf(navigation_id_, response_url, file_name, total,
                    std::move(original_loader), std::move(original_client),
                    std::move(body));
    }
    // A subframe's card needs nothing of the PDF: dropping the loader
    // cancels its request.
  }

 private:
  const bool main_frame_;
  const content::FrameTreeNodeId frame_tree_node_id_;
  const int64_t navigation_id_;
};

}  // namespace

std::unique_ptr<blink::URLLoaderThrottle> MaybeCreatePdfThrottle(
    const network::ResourceRequest& request,
    content::FrameTreeNodeId frame_tree_node_id,
    std::optional<int64_t> navigation_id) {
  Engine* engine = GetEngine();
  if (!engine || engine->pdf_directory.empty() || !navigation_id ||
      !frame_tree_node_id) {
    return nullptr;
  }
  using network::mojom::RequestDestination;
  const RequestDestination destination = request.destination;
  const bool main_frame = destination == RequestDestination::kDocument;
  if (!main_frame && destination != RequestDestination::kIframe &&
      destination != RequestDestination::kFrame &&
      destination != RequestDestination::kEmbed &&
      destination != RequestDestination::kObject) {
    return nullptr;
  }
  return std::make_unique<PdfThrottle>(main_frame, frame_tree_node_id,
                                       *navigation_id);
}

// The file, on a sequence that may block.
class PdfSaver::File {
 public:
  File(const base::FilePath& path, const GURL& url) : path_(path), url_(url) {
    if (base::CreateDirectory(path.DirName())) {
      file_.Initialize(path,
                       base::File::FLAG_CREATE_ALWAYS | base::File::FLAG_WRITE);
    }
    ok_ = file_.IsValid();
    if (!ok_) {
      LOG(ERROR) << "NotolibraEngine: cannot write " << path;
    }
  }

  void Write(std::vector<uint8_t> data) {
    if (ok_ && !file_.WriteAtCurrentPosAndCheck(data)) {
      ok_ = false;
    }
  }

  // Closes the file, applies mandatory macOS com.apple.quarantine xattr before
  // reporting completion, and deletes partial/unquarantined files fail-closed.
  bool Close(bool keep_file) {
    file_.Close();
    if (!keep_file || !ok_) {
      base::DeleteFile(path_);
      return false;
    }
    if (!QuarantineFileMac(path_, url_, GURL())) {
      LOG(ERROR) << "NotolibraEngine: failing closed on PDF quarantine: "
                 << path_;
      base::DeleteFile(path_);
      ok_ = false;
      return false;
    }
    return true;
  }

 private:
  base::FilePath path_;
  GURL url_;
  base::File file_;
  bool ok_ = false;
};

PdfSaver::PdfSaver(uint64_t id,
                   const GURL& url,
                   const base::FilePath& path,
                   int64_t total_bytes,
                   mojo::PendingRemote<network::mojom::URLLoader> loader,
                   mojo::PendingReceiver<network::mojom::URLLoaderClient> client,
                   mojo::ScopedDataPipeConsumerHandle body,
                   Notify notify)
    : id_(id),
      url_(url),
      path_(path),
      total_(total_bytes > 0 ? total_bytes : -1),
      notify_(std::move(notify)),
      file_(base::ThreadPool::CreateSequencedTaskRunner(
                {base::MayBlock(), base::TaskPriority::USER_VISIBLE,
                 base::TaskShutdownBehavior::SKIP_ON_SHUTDOWN}),
            path,
            url) {
  if (loader) {
    loader_.Bind(std::move(loader));
  }
  if (client) {
    client_.Bind(std::move(client));
    client_.set_disconnect_handler(
        base::BindOnce(&PdfSaver::OnClientGone, base::Unretained(this)));
  } else {
    net_error_ = net::OK;
  }
  if (body) {
    drainer_ = std::make_unique<mojo::DataPipeDrainer>(this, std::move(body));
  } else {
    body_done_ = true;
  }
}

PdfSaver::~PdfSaver() = default;

void PdfSaver::Cancel() {
  if (!finishing_) {
    Finish(NE_DOWNLOAD_CANCELLED);
  }
}

void PdfSaver::OnComplete(const network::URLLoaderCompletionStatus& status) {
  net_error_ = status.error_code;
  MaybeFinish();
}

void PdfSaver::OnClientGone() {
  if (!net_error_) {
    // No completion: the request was dropped.
    net_error_ = net::ERR_ABORTED;
  }
  MaybeFinish();
}

void PdfSaver::OnDataAvailable(base::span<const uint8_t> data) {
  if (finishing_) {
    return;
  }
  const size_t chunk = data.size();
  if (chunk > static_cast<size_t>(kMaxPdfBytes) ||
      received_ > kMaxPdfBytes - static_cast<int64_t>(chunk)) {
    LOG(WARNING) << "NotolibraEngine: PDF exceeded " << kMaxPdfBytes
                 << " bytes limit; cancelling " << url_;
    Finish(NE_DOWNLOAD_INTERRUPTED);
    return;
  }
  if (in_flight_bytes_ > kMaxPdfInFlightBytes - static_cast<int64_t>(chunk)) {
    LOG(WARNING) << "NotolibraEngine: PDF in-flight buffer limit exceeded; "
                    "cancelling "
                 << url_;
    Finish(NE_DOWNLOAD_INTERRUPTED);
    return;
  }
  received_ += static_cast<int64_t>(chunk);
  in_flight_bytes_ += static_cast<int64_t>(chunk);
  file_.AsyncCall(&File::Write)
      .WithArgs(std::vector<uint8_t>(data.begin(), data.end()))
      .Then(base::BindOnce(&PdfSaver::OnChunkWritten,
                           weak_factory_.GetWeakPtr(), chunk));
  const base::TimeTicks now = base::TimeTicks::Now();
  if (now - last_progress_ >= kProgressInterval) {
    last_progress_ = now;
    notify_.Run(*this, NE_PDF_PROGRESS);
  }
}

void PdfSaver::OnChunkWritten(size_t chunk_bytes) {
  in_flight_bytes_ -= static_cast<int64_t>(chunk_bytes);
  if (in_flight_bytes_ < 0) {
    in_flight_bytes_ = 0;
  }
}

void PdfSaver::OnDataComplete() {
  body_done_ = true;
  MaybeFinish();
}

void PdfSaver::MaybeFinish() {
  if (finishing_ || !net_error_ || (*net_error_ == net::OK && !body_done_)) {
    return;
  }
  Finish(*net_error_ == net::OK ? NE_DOWNLOAD_COMPLETE
                                : NE_DOWNLOAD_INTERRUPTED);
}

void PdfSaver::Finish(int32_t state) {
  finishing_ = true;
  drainer_.reset();
  client_.reset();
  loader_.reset();
  const bool keep_file = (state == NE_DOWNLOAD_COMPLETE);
  // Reported once everything queued is on disk and quarantined.
  file_.AsyncCall(&File::Close)
      .WithArgs(keep_file)
      .Then(
          base::BindOnce(&PdfSaver::Closed, weak_factory_.GetWeakPtr(), state));
}

void PdfSaver::Closed(int32_t state, bool written) {
  if (state == NE_DOWNLOAD_COMPLETE && !written) {
    state = NE_DOWNLOAD_INTERRUPTED;
  }
  if (state == NE_DOWNLOAD_COMPLETE && total_ < 0) {
    total_ = received_;
  }
  state_ = state;
  finished_ = true;
  notify_.Run(*this, NE_PDF_FINISHED);
}

}  // namespace notolibra
