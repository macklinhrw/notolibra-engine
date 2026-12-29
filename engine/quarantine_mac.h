// Copyright 2026 The Notolibra Authors
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Engine-side macOS Gatekeeper / XProtect quarantine (com.apple.quarantine).
// Applied atomically before downloads or saved PDFs are exposed to callers;
// fails closed if the quarantine xattr cannot be written or verified.

#ifndef NOTOLIBRA_ENGINE_QUARANTINE_MAC_H_
#define NOTOLIBRA_ENGINE_QUARANTINE_MAC_H_

#include "base/files/file_path.h"
#include "components/services/quarantine/public/mojom/quarantine.mojom.h"
#include "mojo/public/cpp/bindings/pending_receiver.h"
#include "url/gurl.h"

namespace notolibra {

// Applies macOS com.apple.quarantine metadata to `path` via
// NSURLQuarantinePropertiesKey and verifies the xattr is present on disk.
// Must run on a thread that allows blocking I/O. Returns false on any error.
bool QuarantineFileMac(const base::FilePath& path,
                       const GURL& source_url,
                       const GURL& referrer_url);

// Binds an in-process quarantine::mojom::Quarantine service for Chromium's
// DownloadManagerDelegate::GetQuarantineConnectionCallback(). Fails closed
// (unlinks the file and reports SECURITY_CHECK_FAILED) if quarantine fails.
void ConnectToQuarantineService(
    mojo::PendingReceiver<quarantine::mojom::Quarantine> receiver);

}  // namespace notolibra

#endif  // NOTOLIBRA_ENGINE_QUARANTINE_MAC_H_
