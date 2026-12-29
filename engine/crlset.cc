// Copyright 2026 The Notolibra Authors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "notolibra/engine/engine.h"

#include <string>
#include <utility>

#include "base/compiler_specific.h"
#include "base/containers/span.h"
#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/functional/bind.h"
#include "base/no_destructor.h"
#include "base/strings/string_view_util.h"
#include "base/task/sequenced_task_runner.h"
#include "base/task/thread_pool.h"
#include "components/crx_file/crx_verifier.h"
#include "content/public/browser/browser_thread.h"
#include "content/public/browser/network_service_instance.h"
#include "crypto/sha2.h"
#include "net/cert/crl_set.h"
#include "notolibra/engine/quarantine_mac.h"
#include "services/cert_verifier/public/mojom/cert_verifier_service_factory.mojom.h"
#include "third_party/zlib/google/zip_reader.h"

namespace {

constexpr size_t kMaxCrx = 4 * 1024 * 1024;

struct Update {
  uint32_t sequence = 0;
  std::string payload;
};

// Only called on the component's sequenced worker. Re-verify the signed
// package on every launch, including when the network is unavailable.
Update Verify(const base::FilePath& dir, std::string bytes) {
  // Lowest signed sequence verified for this build. Even an empty cache
  // must not accept a component older than the release baseline.
  static uint32_t newest = 11005 - 1;
  const auto cache = dir.AppendASCII("revocations.crx3");
  const bool cached = bytes.empty();
  if (cached && (!base::ReadFileToStringWithMaxSize(cache, &bytes, kMaxCrx) ||
                 bytes.empty())) {
    return {};
  }
  base::ScopedTempDir scratch;
  if (!scratch.CreateUniqueTempDirUnderPath(dir)) {
    return {};
  }
  const auto path = scratch.GetPath().AppendASCII("candidate.crx3");
  if (!base::WriteFile(path, bytes) ||
      !notolibra::QuarantineFileMac(
          path, GURL("https://clients2.google.com/service/update2/crx"), GURL())) {
    return {};
  }

  // Chromium chrome/browser/component_updater/crl_set_component_installer.cc
  // kCrlSetPublicKeySHA256. A valid signature for another component won't do.
  const std::vector<uint8_t> key = {
      0x75, 0xda, 0xf8, 0xcb, 0x77, 0x68, 0x40, 0x33, 0x65, 0x4c, 0x97,
      0xe5, 0xc5, 0x1b, 0xcd, 0x81, 0x7b, 0x1e, 0xeb, 0x11, 0x2c, 0xe1,
      0xa4, 0x33, 0x8c, 0xf5, 0x72, 0x5e, 0xed, 0xb8, 0x43, 0x97};
  const auto digest = crypto::SHA256Hash(base::as_byte_span(bytes));
  if (crx_file::Verify(path, crx_file::VerifierFormat::CRX3, {key},
                       std::vector<uint8_t>(digest.begin(), digest.end()),
                       nullptr, nullptr, nullptr) !=
      crx_file::VerifierResult::OK_FULL) {
    return {};
  }
  zip::ZipReader reader;
  if (!reader.OpenFromString(bytes)) {
    return {};
  }
  while (const auto* entry = reader.Next()) {
    if (entry->path_in_original_encoding != "crl-set") {
      continue;
    }
    Update update;
    scoped_refptr<net::CRLSet> parsed;
    if (!reader.ExtractCurrentEntryToString(8 * 1024 * 1024, &update.payload) ||
        !net::CRLSet::Parse(update.payload, &parsed) || parsed->IsExpired() ||
        parsed->sequence() <= newest) {
      return {};
    }
    if (!cached && !base::ReplaceFile(path, cache, nullptr)) {
      return {};
    }
    update.sequence = newest = parsed->sequence();
    return update;
  }
  return {};
}

void Install(ne_crlset_fn done, Update update) {
  auto* engine = notolibra::GetEngine();
  if (!engine || engine->shut_down) {
    return;
  }
  if (update.sequence == 0) {
    if (done) {
      done(0);
    }
    return;
  }
  content::GetCertVerifierServiceFactory()->UpdateCRLSet(
      base::as_byte_span(update.payload),
      base::BindOnce([](ne_crlset_fn callback, uint32_t sequence) {
        if (callback) {
          callback(sequence);
        }
      }, done, update.sequence));
}

}  // namespace

NE_EXPORT void ne_app_update_crlset(ne_app* app, const uint8_t* data,
                                    size_t size, ne_crlset_fn done) {
  if (!content::BrowserThread::CurrentlyOn(content::BrowserThread::UI) ||
      !app || !app->engine || app->engine->shut_down ||
      (data == nullptr) != (size == 0) || size > kMaxCrx) {
    if (done) {
      done(0);
    }
    return;
  }
  static const base::NoDestructor<scoped_refptr<base::SequencedTaskRunner>>
      worker(base::ThreadPool::CreateSequencedTaskRunner({base::MayBlock()}));
  std::string bytes;
  if (data) {
    // SAFETY: the host provides size readable bytes for this call.
    bytes = base::as_string_view(UNSAFE_BUFFERS(base::span(data, size)));
  }
  (*worker)->PostTaskAndReplyWithResult(
      FROM_HERE,
      base::BindOnce(&Verify, app->engine->user_data_dir, std::move(bytes)),
      base::BindOnce(&Install, done));
}
