// Copyright 2026 The Notolibra Authors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "notolibra/engine/quarantine_mac.h"

#import <ApplicationServices/ApplicationServices.h>
#import <Foundation/Foundation.h>
#include <sys/xattr.h>

#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "base/apple/bridging.h"
#include "base/apple/foundation_util.h"
#include "base/files/file_util.h"
#include "base/functional/bind.h"
#include "base/logging.h"
#include "base/strings/sys_string_conversions.h"
#include "base/task/single_thread_task_runner.h"
#include "base/task/thread_pool.h"
#include "base/threading/scoped_blocking_call.h"
#include "components/services/quarantine/quarantine.h"
#include "mojo/public/cpp/bindings/self_owned_receiver.h"
#include "net/base/apple/url_conversions.h"
#include "url/origin.h"

namespace notolibra {

namespace {

GURL SanitizeQuarantineUrl(const GURL& url) {
  if (!url.is_valid() || !url.SchemeIsHTTPOrHTTPS()) {
    return GURL();
  }
  GURL::Replacements strip;
  strip.ClearUsername();
  strip.ClearPassword();
  strip.ClearRef();
  return url.ReplaceComponents(strip);
}

class NotolibraQuarantineService : public quarantine::mojom::Quarantine {
 public:
  NotolibraQuarantineService() = default;
  ~NotolibraQuarantineService() override = default;

  void QuarantineFile(
      const base::FilePath& full_path,
      const GURL& source_url,
      const GURL& referrer_url,
      const std::optional<url::Origin>& request_initiator,
      const std::string& client_guid,
      QuarantineFileCallback callback) override {
    GURL effective_source = source_url;
    if ((!effective_source.is_valid() ||
         !effective_source.SchemeIsHTTPOrHTTPS()) &&
        request_initiator.has_value()) {
      effective_source = request_initiator->GetURL();
    }
    scoped_refptr<base::TaskRunner> reply_runner =
        base::SingleThreadTaskRunner::GetCurrentDefault();
    base::ThreadPool::PostTask(
        FROM_HERE, {base::MayBlock(), base::TaskPriority::USER_VISIBLE},
        base::BindOnce(
            [](base::FilePath path, GURL source, GURL referrer,
               std::optional<url::Origin> initiator, std::string guid,
               scoped_refptr<base::TaskRunner> reply_runner,
               QuarantineFileCallback callback) {
              if (!base::PathExists(path)) {
                reply_runner->PostTask(
                    FROM_HERE,
                    base::BindOnce(
                        std::move(callback),
                        quarantine::mojom::QuarantineFileResult::FILE_MISSING));
                return;
              }
              const bool quarantined =
                  QuarantineFileMac(path, source, referrer);
              if (!quarantined) {
                // Fail closed: remove unquarantined file and report
                // SECURITY_CHECK_FAILED (BaseFile maps ANNOTATION_FAILED to
                // success, so SECURITY_CHECK_FAILED is required to abort).
                base::DeleteFile(path);
                reply_runner->PostTask(
                    FROM_HERE,
                    base::BindOnce(std::move(callback),
                                   quarantine::mojom::QuarantineFileResult::
                                       SECURITY_CHECK_FAILED));
                return;
              }
              // Best-effort kMDItemWhereFroms origin metadata via Chromium's
              // quarantine helper now that com.apple.quarantine is guaranteed.
              quarantine::QuarantineFile(
                  path, source, referrer, initiator, guid,
                  base::BindOnce(
                      [](scoped_refptr<base::TaskRunner> reply_runner,
                         QuarantineFileCallback callback,
                         quarantine::mojom::QuarantineFileResult) {
                        reply_runner->PostTask(
                            FROM_HERE,
                            base::BindOnce(
                                std::move(callback),
                                quarantine::mojom::QuarantineFileResult::OK));
                      },
                      std::move(reply_runner), std::move(callback)));
            },
            full_path, effective_source, referrer_url, request_initiator,
            client_guid, std::move(reply_runner), std::move(callback)));
  }
};

}  // namespace

bool QuarantineFileMac(const base::FilePath& path,
                       const GURL& source_url,
                       const GURL& referrer_url) {
  base::ScopedBlockingCall scoped_blocking_call(FROM_HERE,
                                                base::BlockingType::MAY_BLOCK);
  if (path.empty() || !base::PathExists(path)) {
    return false;
  }

  @autoreleasepool {
    NSURL* file_url = base::apple::FilePathToNSURL(path);
    if (!file_url) {
      LOG(ERROR) << "NotolibraEngine: quarantine FilePathToNSURL failed for "
                 << path;
      return false;
    }

    NSMutableDictionary* properties = [NSMutableDictionary dictionary];
    NSString* agent_name =
        NSBundle.mainBundle.infoDictionary[@"CFBundleName"];
    if (!agent_name || agent_name.length == 0) {
      agent_name = @"Notolibra";
    }
    properties[base::apple::CFToNSPtrCast(kLSQuarantineAgentNameKey)] =
        agent_name;

    NSString* bundle_id = NSBundle.mainBundle.bundleIdentifier;
    if (bundle_id && bundle_id.length > 0) {
      properties[base::apple::CFToNSPtrCast(
          kLSQuarantineAgentBundleIdentifierKey)] = bundle_id;
    }

    const GURL clean_source = SanitizeQuarantineUrl(source_url);
    const GURL clean_referrer = SanitizeQuarantineUrl(referrer_url);
    CFStringRef type = clean_source.is_valid()
                           ? kLSQuarantineTypeWebDownload
                           : kLSQuarantineTypeOtherDownload;
    properties[base::apple::CFToNSPtrCast(kLSQuarantineTypeKey)] =
        base::apple::CFToNSPtrCast(type);

    if (clean_source.is_valid()) {
      if (NSURL* ns_source = net::NSURLWithGURL(clean_source)) {
        properties[base::apple::CFToNSPtrCast(kLSQuarantineDataURLKey)] =
            ns_source;
      }
    }
    if (clean_referrer.is_valid()) {
      if (NSURL* ns_referrer = net::NSURLWithGURL(clean_referrer)) {
        properties[base::apple::CFToNSPtrCast(kLSQuarantineOriginURLKey)] =
            ns_referrer;
      }
    }

    NSError* error = nil;
    BOOL ok = [file_url setResourceValue:properties
                                  forKey:NSURLQuarantinePropertiesKey
                                   error:&error];
    if (!ok) {
      LOG(ERROR) << "NotolibraEngine: failed to set quarantine properties on "
                 << path << ": "
                 << (error ? base::SysNSStringToUTF8(error.localizedDescription)
                           : "unknown error");
      return false;
    }
  }

  // Verify the extended attribute actually landed on the file (not a symlink).
  ssize_t attr_size = getxattr(path.value().c_str(), "com.apple.quarantine",
                               nullptr, 0, 0, XATTR_NOFOLLOW);
  if (attr_size <= 0) {
    LOG(ERROR) << "NotolibraEngine: com.apple.quarantine missing after tag on "
               << path;
    return false;
  }
  return true;
}

void ConnectToQuarantineService(
    mojo::PendingReceiver<quarantine::mojom::Quarantine> receiver) {
  mojo::MakeSelfOwnedReceiver(std::make_unique<NotolibraQuarantineService>(),
                              std::move(receiver));
}

}  // namespace notolibra
