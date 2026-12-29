// Copyright 2026 The Notolibra Authors
// SPDX-License-Identifier: GPL-3.0-or-later
//
// A tab's interface surfaces as data (plan.md §2.6): file choosers, the
// page's context menu and its icon. Each request goes to the app through
// the UI delegate; the app's answer comes back through ne_ui_respond().

#import <AVFoundation/AVFoundation.h>

#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/command_line.h"
#include "base/files/file_path.h"
#include "base/functional/bind.h"
#include "base/strings/utf_string_conversions.h"
#include "base/task/sequenced_task_runner.h"
#include "content/public/browser/browser_context.h"
#include "content/public/browser/download_manager.h"
#include "content/public/browser/download_request_utils.h"
#include "content/public/browser/media_capture_devices.h"
#include "content/public/browser/navigation_controller.h"
#include "content/public/browser/permission_controller.h"
#include "content/public/browser/permission_descriptor_util.h"
#include "content/public/browser/permission_request_description.h"
#include "components/input/native_web_keyboard_event.h"
#include "content/public/browser/keyboard_event_processing_result.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/render_view_host.h"
#include "content/public/browser/render_widget_host.h"
#include "content/public/browser/web_contents.h"
#include "components/download/public/common/download_url_parameters.h"
#include "media/audio/audio_device_description.h"
#include "media/base/media_switches.h"
#include "net/traffic_annotation/network_traffic_annotation.h"
#include "notolibra/engine/engine.h"
#include "notolibra/engine/tab.h"
#include "third_party/blink/public/common/context_menu_data/edit_flags.h"
#include "third_party/blink/public/common/permissions/permission_utils.h"
#include "third_party/blink/public/mojom/context_menu/context_menu.mojom.h"
#include "third_party/blink/public/mojom/frame/fullscreen.mojom.h"
#include "third_party/blink/public/mojom/mediastream/media_stream.mojom.h"
#include "ui/events/keycodes/keyboard_codes.h"
#include "third_party/skia/include/core/SkBitmap.h"
#include "ui/base/clipboard/scoped_clipboard_writer.h"
#include "ui/gfx/codec/png_codec.h"

namespace notolibra {

namespace {

std::string ToString(ne_string_view view) {
  return view.data ? std::string(view.data, view.length) : std::string();
}

bool UsingFakeMediaDevices() {
  return base::CommandLine::ForCurrentProcess()->HasSwitch(
      switches::kUseFakeDeviceForMediaStream);
}

void RequestSystemMediaAccess(AVMediaType media_type,
                              base::OnceCallback<void(bool)> callback) {
  __block base::OnceCallback<void(bool)> block_callback = std::move(callback);
  __block scoped_refptr<base::SequencedTaskRunner> task_runner =
      base::SequencedTaskRunner::GetCurrentDefault();
  [AVCaptureDevice requestAccessForMediaType:media_type
                           completionHandler:^(BOOL granted) {
                             task_runner->PostTask(
                                 FROM_HERE,
                                 base::BindOnce(std::move(block_callback),
                                                granted == YES));
                           }];
}

std::optional<blink::MediaStreamDevice> SelectCaptureDevice(
    blink::mojom::MediaStreamType type,
    const blink::MediaStreamDevices& devices,
    const std::vector<std::string>& requested_ids,
    blink::MediaStreamRequestType request_type) {
  if (!requested_ids.empty()) {
    for (const std::string& id : requested_ids) {
      if (id.empty()) {
        continue;
      }
      for (const blink::MediaStreamDevice& device : devices) {
        if (device.id == id) {
          return device;
        }
      }
    }
    if (std::ranges::any_of(requested_ids,
                            [](const std::string& id) { return !id.empty(); })) {
      return std::nullopt;
    }
  }
  if (!devices.empty()) {
    return devices.front();
  }
  if (request_type == blink::MEDIA_DEVICE_ACCESS &&
      type == blink::mojom::MediaStreamType::DEVICE_AUDIO_CAPTURE) {
    return blink::MediaStreamDevice(
        type, media::AudioDeviceDescription::kDefaultDeviceId, "");
  }
  return std::nullopt;
}

bool IsMediaFrameStillValid(const content::MediaStreamRequest& request) {
  content::RenderFrameHost* rfh = content::RenderFrameHost::FromID(
      request.render_process_id, request.render_frame_id);
  return rfh && rfh->IsActive() && !rfh->IsNestedWithinFencedFrame() &&
         rfh->GetLastCommittedOrigin() == request.url_origin;
}

constexpr net::NetworkTrafficAnnotationTag kContextMenuDownload =
    net::DefineNetworkTrafficAnnotation("notolibra_context_menu_save", R"(
      semantics {
        sender: "Notolibra browser pane"
        description: "Saves a link or image the user chose in a page's context menu."
        trigger: "The user chooses Save Link or Save Image."
        data: "None."
        destination: WEBSITE
      }
      policy {
        cookies_allowed: YES
        setting: "None."
        policy_exception_justification: "Not implemented."
      })");

}  // namespace

void Tab::RunFileChooser(content::RenderFrameHost* render_frame_host,
                         scoped_refptr<content::FileSelectListener> listener,
                         const blink::mojom::FileChooserParams& params) {
  std::vector<std::string> accept;
  for (const std::u16string& type : params.accept_types) {
    accept.push_back(base::UTF16ToUTF8(type));
  }
  std::string accept_types;
  for (size_t i = 0; i < accept.size(); ++i) {
    accept_types += (i ? "," : "") + accept[i];
  }
  std::string origin = render_frame_host->GetLastCommittedOrigin().Serialize();
  std::string default_name = params.default_file_name.value();
  ne_ui_request request = {sizeof(ne_ui_request)};
  request.kind = NE_UI_FILE_CHOOSER;
  request.tab = handle_;
  request.origin = {origin.data(), origin.size()};
  request.message = {default_name.data(), default_name.size()};
  request.detail = {accept_types.data(), accept_types.size()};
  using Mode = blink::mojom::FileChooserParams::Mode;
  request.multiple = params.mode == Mode::kOpenMultiple;
  request.file_mode = params.mode == Mode::kOpenMultiple ? NE_FILE_OPEN_MULTIPLE
                      : params.mode == Mode::kUploadFolder ? NE_FILE_OPEN_FOLDER
                      : params.mode == Mode::kSave         ? NE_FILE_SAVE
                                                           : NE_FILE_OPEN;
  const Mode mode = params.mode;
  GetEngine()->SendUiRequest(
      request, this,
      base::BindOnce(
          [](scoped_refptr<content::FileSelectListener> listener, Mode mode,
             const ne_ui_response* response) {
            if (!response || !response->accept || response->path_count == 0 ||
                !response->paths) {
              listener->FileSelectionCanceled();
              return;
            }
            if ((mode == Mode::kOpen || mode == Mode::kSave) &&
                response->path_count != 1) {
              listener->FileSelectionCanceled();
              return;
            }
            std::vector<blink::mojom::FileChooserFileInfoPtr> files;
            // SAFETY: the response carries path_count paths and paths != null.
            auto paths = UNSAFE_BUFFERS(
                base::span(response->paths, response->path_count));
            for (const ne_string_view& path : paths) {
              std::string path_str = ToString(path);
              if (path_str.empty() ||
                  path_str.find('\0') != std::string::npos) {
                listener->FileSelectionCanceled();
                return;
              }
              files.push_back(blink::mojom::FileChooserFileInfo::NewNativeFile(
                  blink::mojom::NativeFileInfo::New(
                      base::FilePath(path_str), std::u16string(),
                      std::vector<std::u16string>())));
            }
            base::FilePath base_dir;
            if (mode == Mode::kUploadFolder && !paths.empty()) {
              base_dir = base::FilePath(ToString(paths[0]));
            }
            listener->FileSelected(std::move(files), base_dir, mode);
          },
          std::move(listener), mode));
}

void Tab::RequestMediaAccessPermission(
    content::WebContents* web_contents,
    const content::MediaStreamRequest& request,
    content::MediaResponseCallback callback) {
  const bool want_audio =
      request.audio_type == blink::mojom::MediaStreamType::DEVICE_AUDIO_CAPTURE;
  const bool want_video =
      request.video_type == blink::mojom::MediaStreamType::DEVICE_VIDEO_CAPTURE;
  if ((request.audio_type != blink::mojom::MediaStreamType::NO_SERVICE &&
       !want_audio) ||
      (request.video_type != blink::mojom::MediaStreamType::NO_SERVICE &&
       !want_video) ||
      (!want_audio && !want_video)) {
    std::move(callback).Run(
        blink::mojom::StreamDevicesSet(),
        blink::mojom::MediaStreamRequestResult::NOT_SUPPORTED, nullptr);
    return;
  }

  content::RenderFrameHost* render_frame_host =
      content::RenderFrameHost::FromID(request.render_process_id,
                                       request.render_frame_id);
  if (!render_frame_host || !render_frame_host->IsActive() ||
      render_frame_host->IsNestedWithinFencedFrame()) {
    std::move(callback).Run(
        blink::mojom::StreamDevicesSet(),
        blink::mojom::MediaStreamRequestResult::INVALID_STATE, nullptr);
    return;
  }
  if (request.url_origin != render_frame_host->GetLastCommittedOrigin()) {
    std::move(callback).Run(
        blink::mojom::StreamDevicesSet(),
        blink::mojom::MediaStreamRequestResult::INVALID_SECURITY_ORIGIN,
        nullptr);
    return;
  }

  content::PermissionController* controller =
      web_contents_->GetBrowserContext()->GetPermissionController();
  if (!controller) {
    std::move(callback).Run(
        blink::mojom::StreamDevicesSet(),
        blink::mojom::MediaStreamRequestResult::PERMISSION_DENIED, nullptr);
    return;
  }

  std::vector<blink::PermissionType> requested_types;
  if (want_audio) {
    requested_types.push_back(blink::PermissionType::AUDIO_CAPTURE);
  }
  if (want_video) {
    requested_types.push_back(blink::PermissionType::VIDEO_CAPTURE);
  }

  std::vector<blink::mojom::PermissionDescriptorPtr> to_request;
  for (blink::PermissionType type : requested_types) {
    auto descriptor = content::PermissionDescriptorUtil::
        CreatePermissionDescriptorForPermissionType(type);
    content::PermissionStatus status =
        controller->GetPermissionStatusForCurrentDocument(descriptor,
                                                          render_frame_host);
    if (status == content::PermissionStatus::DENIED) {
      std::move(callback).Run(
          blink::mojom::StreamDevicesSet(),
          blink::mojom::MediaStreamRequestResult::PERMISSION_DENIED, nullptr);
      return;
    }
    if (status != content::PermissionStatus::GRANTED) {
      to_request.push_back(std::move(descriptor));
    }
  }

  if (to_request.empty()) {
    CompleteMediaAccessRequest(request, std::move(callback),
                               /*audio_os_checked=*/false,
                               /*video_os_checked=*/false);
    return;
  }

  controller->RequestPermissionsFromCurrentDocument(
      render_frame_host,
      content::PermissionRequestDescription(std::move(to_request),
                                            request.user_gesture),
      base::BindOnce(&Tab::OnMediaPermissionsResult, weak_factory_.GetWeakPtr(),
                     request, std::move(callback)));
}

void Tab::OnMediaPermissionsResult(
    const content::MediaStreamRequest& request,
    content::MediaResponseCallback callback,
    const std::vector<content::PermissionResult>& results) {
  if (!IsMediaFrameStillValid(request)) {
    std::move(callback).Run(
        blink::mojom::StreamDevicesSet(),
        blink::mojom::MediaStreamRequestResult::INVALID_SECURITY_ORIGIN,
        nullptr);
    return;
  }
  for (const content::PermissionResult& result : results) {
    if (result.status != content::PermissionStatus::GRANTED) {
      std::move(callback).Run(
          blink::mojom::StreamDevicesSet(),
          blink::mojom::MediaStreamRequestResult::PERMISSION_DENIED, nullptr);
      return;
    }
  }
  CompleteMediaAccessRequest(request, std::move(callback),
                             /*audio_os_checked=*/false,
                             /*video_os_checked=*/false);
}

void Tab::CompleteMediaAccessRequest(const content::MediaStreamRequest& request,
                                     content::MediaResponseCallback callback,
                                     bool audio_os_checked,
                                     bool video_os_checked) {
  if (!IsMediaFrameStillValid(request)) {
    std::move(callback).Run(
        blink::mojom::StreamDevicesSet(),
        blink::mojom::MediaStreamRequestResult::INVALID_SECURITY_ORIGIN,
        nullptr);
    return;
  }
  const bool want_audio =
      request.audio_type == blink::mojom::MediaStreamType::DEVICE_AUDIO_CAPTURE;
  const bool want_video =
      request.video_type == blink::mojom::MediaStreamType::DEVICE_VIDEO_CAPTURE;

  if (!UsingFakeMediaDevices()) {
    if (want_audio && !audio_os_checked) {
      AVAuthorizationStatus status =
          [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio];
      if (status == AVAuthorizationStatusNotDetermined) {
        RequestSystemMediaAccess(
            AVMediaTypeAudio,
            base::BindOnce(
                [](base::WeakPtr<Tab> self,
                   content::MediaStreamRequest request,
                   content::MediaResponseCallback callback, bool video_checked,
                   bool granted) {
                  if (!self) {
                    std::move(callback).Run(
                        blink::mojom::StreamDevicesSet(),
                        blink::mojom::MediaStreamRequestResult::
                            FAILED_DUE_TO_SHUTDOWN_OTHER,
                        nullptr);
                    return;
                  }
                  if (!granted) {
                    std::move(callback).Run(
                        blink::mojom::StreamDevicesSet(),
                        blink::mojom::MediaStreamRequestResult::
                            PERMISSION_DENIED_BY_SYSTEM,
                        nullptr);
                    return;
                  }
                  self->CompleteMediaAccessRequest(request, std::move(callback),
                                                   /*audio_os_checked=*/true,
                                                   video_checked);
                },
                weak_factory_.GetWeakPtr(), request, std::move(callback),
                video_os_checked));
        return;
      }
      if (status != AVAuthorizationStatusAuthorized) {
        std::move(callback).Run(
            blink::mojom::StreamDevicesSet(),
            blink::mojom::MediaStreamRequestResult::PERMISSION_DENIED_BY_SYSTEM,
            nullptr);
        return;
      }
      audio_os_checked = true;
    }

    if (want_video && !video_os_checked) {
      AVAuthorizationStatus status =
          [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo];
      if (status == AVAuthorizationStatusNotDetermined) {
        RequestSystemMediaAccess(
            AVMediaTypeVideo,
            base::BindOnce(
                [](base::WeakPtr<Tab> self,
                   content::MediaStreamRequest request,
                   content::MediaResponseCallback callback, bool audio_checked,
                   bool granted) {
                  if (!self) {
                    std::move(callback).Run(
                        blink::mojom::StreamDevicesSet(),
                        blink::mojom::MediaStreamRequestResult::
                            FAILED_DUE_TO_SHUTDOWN_OTHER,
                        nullptr);
                    return;
                  }
                  if (!granted) {
                    std::move(callback).Run(
                        blink::mojom::StreamDevicesSet(),
                        blink::mojom::MediaStreamRequestResult::
                            PERMISSION_DENIED_BY_SYSTEM,
                        nullptr);
                    return;
                  }
                  self->CompleteMediaAccessRequest(request, std::move(callback),
                                                   audio_checked,
                                                   /*video_os_checked=*/true);
                },
                weak_factory_.GetWeakPtr(), request, std::move(callback),
                audio_os_checked));
        return;
      }
      if (status != AVAuthorizationStatusAuthorized) {
        std::move(callback).Run(
            blink::mojom::StreamDevicesSet(),
            blink::mojom::MediaStreamRequestResult::PERMISSION_DENIED_BY_SYSTEM,
            nullptr);
        return;
      }
      video_os_checked = true;
    }
  }

  blink::mojom::StreamDevicesPtr devices = blink::mojom::StreamDevices::New();
  if (want_audio) {
    const blink::MediaStreamDevices& audio_devices =
        content::MediaCaptureDevices::GetInstance()->GetAudioCaptureDevices();
    devices->audio_device = SelectCaptureDevice(
        request.audio_type, audio_devices, request.requested_audio_device_ids,
        request.request_type);
  }
  if (want_video) {
    const blink::MediaStreamDevices& video_devices =
        content::MediaCaptureDevices::GetInstance()->GetVideoCaptureDevices();
    devices->video_device = SelectCaptureDevice(
        request.video_type, video_devices, request.requested_video_device_ids,
        request.request_type);
  }

  if ((want_audio && !devices->audio_device.has_value()) ||
      (want_video && !devices->video_device.has_value())) {
    std::move(callback).Run(
        blink::mojom::StreamDevicesSet(),
        blink::mojom::MediaStreamRequestResult::NO_HARDWARE, nullptr);
    return;
  }

  blink::mojom::StreamDevicesSet stream_devices_set;
  stream_devices_set.stream_devices.push_back(std::move(devices));
  std::move(callback).Run(stream_devices_set,
                          blink::mojom::MediaStreamRequestResult::OK, nullptr);
}

bool Tab::CheckMediaAccessPermission(
    content::RenderFrameHost* render_frame_host,
    const url::Origin& security_origin,
    blink::mojom::MediaStreamType type) {
  if (!render_frame_host || !render_frame_host->IsActive() ||
      security_origin != render_frame_host->GetLastCommittedOrigin()) {
    return false;
  }
  blink::PermissionType permission;
  AVMediaType av_type = nullptr;
  switch (type) {
    case blink::mojom::MediaStreamType::DEVICE_AUDIO_CAPTURE:
      permission = blink::PermissionType::AUDIO_CAPTURE;
      av_type = AVMediaTypeAudio;
      break;
    case blink::mojom::MediaStreamType::DEVICE_VIDEO_CAPTURE:
      permission = blink::PermissionType::VIDEO_CAPTURE;
      av_type = AVMediaTypeVideo;
      break;
    default:
      return false;
  }
  if (!UsingFakeMediaDevices() && av_type &&
      [AVCaptureDevice authorizationStatusForMediaType:av_type] !=
          AVAuthorizationStatusAuthorized) {
    return false;
  }
  content::PermissionController* controller =
      web_contents_->GetBrowserContext()->GetPermissionController();
  if (!controller) {
    return false;
  }
  return controller->GetPermissionStatusForCurrentDocument(
             content::PermissionDescriptorUtil::
                 CreatePermissionDescriptorForPermissionType(permission),
             render_frame_host) == blink::mojom::PermissionStatus::GRANTED;
}

void Tab::RequestKeyboardLock(content::WebContents* web_contents,
                              bool esc_key_locked) {
  content::RenderFrameHost* main_frame =
      web_contents ? web_contents->GetPrimaryMainFrame() : nullptr;
  content::PermissionController* controller =
      web_contents && web_contents->GetBrowserContext()
          ? web_contents->GetBrowserContext()->GetPermissionController()
          : nullptr;
  const bool allowed =
      main_frame && main_frame->IsActive() && controller &&
      controller->GetPermissionStatusForCurrentDocument(
          content::PermissionDescriptorUtil::
              CreatePermissionDescriptorForPermissionType(
                  blink::PermissionType::KEYBOARD_LOCK),
          main_frame) == blink::mojom::PermissionStatus::GRANTED;
  if (web_contents) {
    web_contents->GotResponseToKeyboardLockRequest(allowed);
  }
}

void Tab::EnterFullscreenModeForTab(
    content::RenderFrameHost* requesting_frame,
    const blink::mojom::FullscreenOptions& options) {
  if (fullscreen_) {
    return;
  }
  fullscreen_ = true;
  web_contents_->GetPrimaryMainFrame()
      ->GetRenderViewHost()
      ->GetWidget()
      ->SynchronizeVisualProperties();
}

void Tab::ExitFullscreenModeForTab(content::WebContents* web_contents) {
  if (!fullscreen_) {
    return;
  }
  fullscreen_ = false;
  web_contents_->GetPrimaryMainFrame()
      ->GetRenderViewHost()
      ->GetWidget()
      ->SynchronizeVisualProperties();
}

bool Tab::IsFullscreenForTabOrPending(
    const content::WebContents* web_contents) {
  return fullscreen_;
}

content::KeyboardEventProcessingResult Tab::PreHandleKeyboardEvent(
    content::WebContents* source,
    const input::NativeWebKeyboardEvent& event) {
  if (fullscreen_ && event.windows_key_code == ui::VKEY_ESCAPE &&
      event.GetType() == blink::WebInputEvent::Type::kRawKeyDown) {
    web_contents_->ExitFullscreen(/*will_cause_resize=*/true);
    return content::KeyboardEventProcessingResult::HANDLED;
  }
  return content::KeyboardEventProcessingResult::NOT_HANDLED;
}

bool Tab::HandleContextMenu(content::RenderFrameHost& render_frame_host,
                            const content::ContextMenuParams& params) {
  struct Item {
    int command;
    const char* label;
    bool enabled;
  };
  std::vector<Item> items;
  auto separator = [&] {
    if (!items.empty() && items.back().command != -1) {
      items.push_back({-1, "", false});
    }
  };
  const int flags = params.edit_flags;
  using MediaType = blink::mojom::ContextMenuDataMediaType;
  if (params.link_url.is_valid()) {
    items.push_back({NE_CONTEXT_OPEN_LINK_IN_NEW_TAB, "Open Link in New Tab", true});
    items.push_back({NE_CONTEXT_COPY_LINK, "Copy Link Address", true});
    items.push_back({NE_CONTEXT_SAVE_LINK, "Save Link As…", true});
  }
  if (params.media_type == MediaType::kImage && params.src_url.is_valid()) {
    separator();
    items.push_back({NE_CONTEXT_OPEN_IMAGE_IN_NEW_TAB, "Open Image in New Tab", true});
    items.push_back({NE_CONTEXT_COPY_IMAGE, "Copy Image", params.has_image_contents});
    items.push_back({NE_CONTEXT_COPY_IMAGE_URL, "Copy Image Address", true});
    items.push_back({NE_CONTEXT_SAVE_IMAGE, "Save Image As…", true});
  }
  if (params.is_editable) {
    separator();
    items.push_back({NE_CONTEXT_UNDO, "Undo", (flags & blink::ContextMenuDataEditFlags::kCanUndo) != 0});
    items.push_back({NE_CONTEXT_REDO, "Redo", (flags & blink::ContextMenuDataEditFlags::kCanRedo) != 0});
    separator();
    items.push_back({NE_CONTEXT_CUT, "Cut", (flags & blink::ContextMenuDataEditFlags::kCanCut) != 0});
    items.push_back({NE_CONTEXT_COPY, "Copy", (flags & blink::ContextMenuDataEditFlags::kCanCopy) != 0});
    items.push_back({NE_CONTEXT_PASTE, "Paste", (flags & blink::ContextMenuDataEditFlags::kCanPaste) != 0});
    items.push_back({NE_CONTEXT_PASTE_AND_MATCH_STYLE, "Paste and Match Style", (flags & blink::ContextMenuDataEditFlags::kCanPaste) != 0});
    items.push_back({NE_CONTEXT_SELECT_ALL, "Select All", (flags & blink::ContextMenuDataEditFlags::kCanSelectAll) != 0});
  } else if (!params.selection_text.empty()) {
    separator();
    items.push_back({NE_CONTEXT_COPY, "Copy", true});
  }
  if (!params.link_url.is_valid() && params.media_type == MediaType::kNone &&
      !params.is_editable && params.selection_text.empty()) {
    auto& controller = web_contents_->GetController();
    items.push_back({NE_CONTEXT_BACK, "Back", controller.CanGoBack()});
    items.push_back({NE_CONTEXT_FORWARD, "Forward", controller.CanGoForward()});
    items.push_back({NE_CONTEXT_RELOAD, "Reload", true});
  }
  if (!items.empty() && items.back().command == -1) {
    items.pop_back();
  }
  std::vector<ne_menu_item> out;
  for (const Item& item : items) {
    ne_menu_item entry = {};
    entry.command_id = item.command;
    entry.label = {item.label, strlen(item.label)};
    entry.enabled = item.enabled;
    entry.submenu_index = -1;
    entry.kind = item.command == -1 ? NE_MENU_ITEM_SEPARATOR : NE_MENU_ITEM_COMMAND;
    out.push_back(entry);
  }
  std::string link = params.link_url.is_valid() ? params.link_url.spec() : "";
  std::string src = params.src_url.is_valid() ? params.src_url.spec() : "";
  std::string selection = base::UTF16ToUTF8(params.selection_text);
  std::string origin = render_frame_host.GetLastCommittedOrigin().Serialize();
  ne_ui_request request = {sizeof(ne_ui_request)};
  request.kind = NE_UI_CONTEXT_MENU;
  request.tab = handle_;
  request.origin = {origin.data(), origin.size()};
  request.message = {selection.data(), selection.size()};
  request.url = {link.data(), link.size()};
  request.src_url = {src.data(), src.size()};
  request.anchor = {static_cast<double>(params.x), static_cast<double>(params.y), 0, 0};
  request.items = out.data();
  request.item_count = out.size();
  request.is_editable = params.is_editable;
  switch (params.media_type) {
    case MediaType::kImage:
      request.media_type = NE_MEDIA_IMAGE;
      break;
    case MediaType::kVideo:
      request.media_type = NE_MEDIA_VIDEO;
      break;
    case MediaType::kAudio:
      request.media_type = NE_MEDIA_AUDIO;
      break;
    case MediaType::kCanvas:
      request.media_type = NE_MEDIA_CANVAS;
      break;
    case MediaType::kNone:
      request.media_type = NE_MEDIA_NONE;
      break;
    default:
      request.media_type = NE_MEDIA_OTHER;
      break;
  }
  GetEngine()->SendUiRequest(
      request, this,
      base::BindOnce(
          [](base::WeakPtr<Tab> self, content::GlobalRenderFrameHostId frame,
             content::ContextMenuParams params, const ne_ui_response* response) {
            if (self && response && response->accept) {
              self->RunContextCommand(response->command_id, frame, params);
            }
          },
          weak_factory_.GetWeakPtr(), render_frame_host.GetGlobalId(), params));
  return true;
}

void Tab::RunContextCommand(int command,
                            content::GlobalRenderFrameHostId frame_id,
                            const content::ContextMenuParams& params) {
  content::RenderFrameHost* frame = content::RenderFrameHost::FromID(frame_id);
  auto& controller = web_contents_->GetController();
  auto download = [&](const GURL& url) {
    if (!url.is_valid()) {
      return;
    }
    web_contents_->GetBrowserContext()->GetDownloadManager()->DownloadUrl(
        content::DownloadRequestUtils::CreateDownloadForWebContentsMainFrame(
            web_contents_.get(), url, kContextMenuDownload));
  };
  switch (command) {
    case NE_CONTEXT_BACK:
      if (controller.CanGoBack()) {
        controller.GoBack();
      }
      break;
    case NE_CONTEXT_FORWARD:
      if (controller.CanGoForward()) {
        controller.GoForward();
      }
      break;
    case NE_CONTEXT_RELOAD:
      controller.Reload(content::ReloadType::NORMAL, false);
      break;
    case NE_CONTEXT_COPY_LINK: {
      ui::ScopedClipboardWriter writer(ui::ClipboardBuffer::kCopyPaste);
      writer.WriteText(base::UTF8ToUTF16(params.link_url.spec()));
      break;
    }
    case NE_CONTEXT_SAVE_LINK:
      download(params.link_url);
      break;
    case NE_CONTEXT_COPY_IMAGE:
      if (frame) {
        frame->CopyImageAt(params.x, params.y);
      }
      break;
    case NE_CONTEXT_COPY_IMAGE_URL: {
      ui::ScopedClipboardWriter writer(ui::ClipboardBuffer::kCopyPaste);
      writer.WriteText(base::UTF8ToUTF16(params.src_url.spec()));
      break;
    }
    case NE_CONTEXT_SAVE_IMAGE:
      download(params.src_url);
      break;
    case NE_CONTEXT_UNDO:
      web_contents_->Undo();
      break;
    case NE_CONTEXT_REDO:
      web_contents_->Redo();
      break;
    case NE_CONTEXT_CUT:
      web_contents_->Cut();
      break;
    case NE_CONTEXT_COPY:
      web_contents_->Copy();
      break;
    case NE_CONTEXT_PASTE:
      web_contents_->Paste();
      break;
    case NE_CONTEXT_PASTE_AND_MATCH_STYLE:
      web_contents_->PasteAndMatchStyle();
      break;
    case NE_CONTEXT_SELECT_ALL:
      web_contents_->SelectAll();
      break;
    default:
      // The app's own commands (opening in a new tab): nothing to do here.
      break;
  }
}

void Tab::DidUpdateFaviconURL(
    content::RenderFrameHost* render_frame_host,
    const std::vector<blink::mojom::FaviconURLPtr>& candidates,
    blink::mojom::FaviconUpdateReason reason) {
  Engine* engine = GetEngine();
  if (!engine->has_ui_delegate || !engine->ui_delegate.on_favicon) {
    return;
  }
  for (const auto& candidate : candidates) {
    if (candidate->icon_type == blink::mojom::FaviconIconType::kFavicon &&
        candidate->icon_url.is_valid()) {
      // 32 pixels: a 16-point icon at 2x.
      web_contents_->DownloadImage(
          candidate->icon_url, /*is_favicon=*/true, gfx::Size(32, 32),
          /*max_bitmap_size=*/64, /*bypass_cache=*/false,
          base::BindOnce(&Tab::FaviconDownloaded, weak_factory_.GetWeakPtr()));
      return;
    }
  }
}

void Tab::FaviconDownloaded(int id,
                            int http_status_code,
                            const GURL& image_url,
                            const std::vector<SkBitmap>& bitmaps,
                            const std::vector<gfx::Size>& sizes) {
  Engine* engine = GetEngine();
  if (bitmaps.empty() || !engine->has_ui_delegate ||
      !engine->ui_delegate.on_favicon) {
    return;
  }
  // The bitmap closest to 32 pixels.
  const SkBitmap* best = &bitmaps[0];
  for (const SkBitmap& bitmap : bitmaps) {
    if (std::abs(bitmap.width() - 32) < std::abs(best->width() - 32)) {
      best = &bitmap;
    }
  }
  std::optional<std::vector<uint8_t>> png =
      gfx::PNGCodec::EncodeBGRASkBitmap(*best, /*discard_transparency=*/false);
  if (!png) {
    return;
  }
  std::string url = image_url.spec();
  engine->ui_delegate.on_favicon(engine->ui_delegate.user_data, handle_,
                                 {url.data(), url.size()}, png->data(),
                                 png->size());
}

}  // namespace notolibra
