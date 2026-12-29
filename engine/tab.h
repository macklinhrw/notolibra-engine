// Copyright 2026 The Notolibra Authors
// SPDX-License-Identifier: GPL-3.0-or-later
//
// One page (ne_tab). Phase 0 renders windowless: the WebContents' NSView is
// never put in a window (as content_shell's headless web test mode does), and
// Viz's frame capturer delivers its frames as IOSurfaces, which the app shows
// in a pane (plan.md §2.5, off-screen compositing). Frames are held until the
// app releases them, so there is no copy. The plan's own
// RenderWidgetHostView (adapted from CEF's) replaces the windowless
// RenderWidgetHostViewMac later; the API doesn't change.

#ifndef NOTOLIBRA_ENGINE_TAB_H_
#define NOTOLIBRA_ENGINE_TAB_H_

#include <IOSurface/IOSurface.h>

#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/apple/scoped_cftyperef.h"
#include "base/apple/scoped_mach_port.h"
#include "base/functional/callback_helpers.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/weak_ptr.h"
#include "base/time/time.h"
#include "base/timer/timer.h"
#include "components/viz/host/client_frame_sink_video_capturer.h"
#include "content/public/browser/context_menu_params.h"
#include "content/public/browser/file_select_listener.h"
#include "content/public/browser/global_routing_id.h"
#include "content/public/browser/javascript_dialog_manager.h"
#include "content/public/browser/media_stream_request.h"
#include "content/public/browser/permission_result.h"
#include "third_party/blink/public/mojom/choosers/file_chooser.mojom.h"
#include "third_party/blink/public/mojom/favicon/favicon_url.mojom.h"
#include "content/public/browser/web_contents_delegate.h"
#include "content/public/browser/web_contents_observer.h"
#include "mojo/public/cpp/bindings/remote.h"
#include "mojo/public/cpp/system/data_pipe.h"
#include "ne_engine.h"
#include "services/network/public/mojom/url_loader.mojom.h"
#include "services/viz/privileged/mojom/compositing/frame_sink_video_capture.mojom.h"
#include "ui/gfx/ca_layer_params.h"
#include "ui/gfx/geometry/point_f.h"
#include "ui/gfx/geometry/size.h"
#include "ui/gfx/range/range.h"
#include "url/gurl.h"

namespace content {
class BrowserContext;
class RenderWidgetHostView;
class WebContents;
}  // namespace content

namespace notolibra {

class PdfSaver;
class ViewBridge;

// A replacement range from the API (-1, -1: none).
gfx::Range ImeRange(int32_t start, int32_t end);

class Tab : public content::WebContentsDelegate,
            public content::WebContentsObserver,
            public content::JavaScriptDialogManager,
            public viz::mojom::FrameSinkVideoConsumer {
 public:
  Tab(ne_tab* handle,
      content::BrowserContext* context,
      const ne_tab_config& config);
  // Adopts a page Chromium created (window.open, target=_blank).
  Tab(ne_tab* handle, std::unique_ptr<content::WebContents> contents);
  ~Tab() override;

  static Tab* FromWebContents(content::WebContents* contents);

  ne_tab* handle() { return handle_; }
  // ne_tab_id(): never reused.
  uint64_t id() const { return id_; }
  content::WebContents* web_contents() { return web_contents_.get(); }

  void Load(const std::string& url);
  void SetPresenter(const ne_presenter* presenter);
  // The app's surface colour (ne_tab_set_surface_color): the views'
  // background, about:blank's and error pages'.
  void SetSurfaceColor(uint32_t argb);
  void SetViewSize(double width, double height, double scale_factor);
  void ReleaseFrame(uint64_t frame_id);
  void SetCapture(bool enabled);
  void Snapshot(int32_t step, ne_snapshot_fn done, void* user_data);
  void SetVisible(bool visible);
  void SetFocus(bool focused);
  void SendInput(const ne_input_event& event);
  void Edit(ne_edit_command command);
  void Find(const std::string& text, uint32_t flags);
  void StopFinding(bool keep_selection);
  void Eval(const std::string& script,
            ne_eval_reason reason,
            ne_eval_fn done,
            void* user_data);
  void EvalInFrame(ne_frame_id frame,
                   const std::string& script,
                   ne_world world,
                   ne_eval_fn done,
                   void* user_data);
  void ForEachFrame(ne_frame_fn fn, void* user_data);

  // Input methods, through the page's view bridge.
  void ImeSetComposition(const std::u16string& text,
                         int selection_start,
                         int selection_end,
                         const gfx::Range& replacement);
  void ImeCommit(const std::u16string& text, const gfx::Range& replacement);
  void ImeFinish();
  void ImeCancel();
  bool ImeCaretRect(ne_rect* out_rect);

  // PDFs (pdf.h, ne_pdf_event). The document the engine commits for a PDF
  // response: in the main frame, empty but for the file's name; in a
  // subframe, a card with an "Open PDF" link.
  std::string PdfDocumentHtml(const std::string& file_name,
                              const GURL& url,
                              bool main_frame) const;
  // A main-frame navigation's PDF response: saves its body (`body`, with
  // the original loader and client kept alive) and tells the app.
  void StartPdf(int64_t navigation_id,
                const GURL& url,
                const std::string& file_name,
                int64_t total_bytes,
                mojo::PendingRemote<network::mojom::URLLoader> loader,
                mojo::PendingReceiver<network::mojom::URLLoaderClient> client,
                mojo::ScopedDataPipeConsumerHandle body);

  // Where the last pointer event was, in the page's view.
  gfx::PointF last_pointer() const { return last_pointer_; }

  // The page's view on screen (the primary main frame's), or null.
  content::RenderWidgetHostView* view();

  // From the view bridge (view_bridge.h), for the page on screen.
  // A compositor frame of the page's renderer activated in Viz.
  void OnRendererFrame(base::TimeTicks activation_time);
  void NotifyCursor(int kind);
  void NotifyTextInputState(int32_t type, uint32_t flags);
  void NotifyImeCancel();
  void NotifyTooltip(const std::string& text);
  void NotifyBackgroundColor(uint32_t color);
  // `bridge`'s widget is gone; the bridge is deleted soon.
  void ViewBridgeGone(ViewBridge* bridge);

  // content::WebContentsDelegate:
  void NavigationStateChanged(content::WebContents* source,
                              content::InvalidateTypes changed_flags) override;
  void LoadingStateChanged(content::WebContents* source,
                           bool should_show_loading_ui) override;
  content::WebContents* AddNewContents(
      content::WebContents* source,
      std::unique_ptr<content::WebContents> new_contents,
      const GURL& target_url,
      WindowOpenDisposition disposition,
      const blink::mojom::WindowFeatures& window_features,
      bool user_gesture,
      bool* was_blocked) override;
  content::WebContents* OpenURLFromTab(
      content::WebContents* source,
      const content::OpenURLParams& params,
      base::OnceCallback<void(content::NavigationHandle&)>
          navigation_handle_callback) override;
  void FindReply(content::WebContents* web_contents,
                 int request_id,
                 int number_of_matches,
                 const gfx::Rect& selection_rect,
                 int active_match_ordinal,
                 bool final_update) override;
  bool DidAddMessageToConsole(content::WebContents* source,
                              blink::mojom::ConsoleMessageLevel log_level,
                              const std::u16string& message,
                              int32_t line_no,
                              const std::u16string& source_id) override;
  content::JavaScriptDialogManager* GetJavaScriptDialogManager(
      content::WebContents* source) override;
  void RunFileChooser(content::RenderFrameHost* render_frame_host,
                      scoped_refptr<content::FileSelectListener> listener,
                      const blink::mojom::FileChooserParams& params) override;
  void RequestMediaAccessPermission(
      content::WebContents* web_contents,
      const content::MediaStreamRequest& request,
      content::MediaResponseCallback callback) override;
  bool CheckMediaAccessPermission(
      content::RenderFrameHost* render_frame_host,
      const url::Origin& security_origin,
      blink::mojom::MediaStreamType type) override;
  void RequestKeyboardLock(content::WebContents* web_contents,
                           bool esc_key_locked) override;
  bool HandleContextMenu(content::RenderFrameHost& render_frame_host,
                         const content::ContextMenuParams& params) override;
  // Element fullscreen (a video's fullscreen button) fills the page's own
  // view, the app's pane, as content_shell's does its window; Escape leaves.
  void EnterFullscreenModeForTab(
      content::RenderFrameHost* requesting_frame,
      const blink::mojom::FullscreenOptions& options) override;
  void ExitFullscreenModeForTab(content::WebContents* web_contents) override;
  bool IsFullscreenForTabOrPending(
      const content::WebContents* web_contents) override;
  content::KeyboardEventProcessingResult PreHandleKeyboardEvent(
      content::WebContents* source,
      const input::NativeWebKeyboardEvent& event) override;

  // content::WebContentsObserver:
  void RenderViewReady() override;
  void RenderFrameHostChanged(content::RenderFrameHost* old_host,
                              content::RenderFrameHost* new_host) override;
  void PrimaryPageChanged(content::Page& page) override;
  void DidGetUserInteraction(const blink::WebInputEvent& event) override;
  void OnFirstContentfulPaintInPrimaryMainFrame(
      base::TimeTicks presentation_time) override;
  void PrimaryMainFrameRenderProcessGone(
      base::TerminationStatus status) override;
  void TitleWasSet(content::NavigationEntry* entry) override;
  void DidStopLoading() override;
  void DidStartNavigation(
      content::NavigationHandle* navigation_handle) override;
  void ReadyToCommitNavigation(
      content::NavigationHandle* navigation_handle) override;
  void DidFinishNavigation(
      content::NavigationHandle* navigation_handle) override;
  void DidFinishLoad(content::RenderFrameHost* render_frame_host,
                     const GURL& validated_url) override;
  void OnBackgroundColorChanged() override;
  void DidChangeVisibleSecurityState() override;
  void DidUpdateFaviconURL(
      content::RenderFrameHost* render_frame_host,
      const std::vector<blink::mojom::FaviconURLPtr>& candidates,
      blink::mojom::FaviconUpdateReason reason) override;
  void OnDidAddMessageToConsole(
      content::RenderFrameHost* source_frame,
      blink::mojom::ConsoleMessageLevel log_level,
      const std::u16string& message,
      int32_t line_no,
      const std::u16string& source_id,
      const std::optional<std::u16string>& untrusted_stack_trace) override;

  // content::JavaScriptDialogManager:
  void RunJavaScriptDialog(content::WebContents* web_contents,
                           content::RenderFrameHost* render_frame_host,
                           content::JavaScriptDialogType dialog_type,
                           const std::u16string& message_text,
                           const std::u16string& default_prompt_text,
                           DialogClosedCallback callback,
                           bool* did_suppress_message) override;
  void RunBeforeUnloadDialog(content::WebContents* web_contents,
                             content::RenderFrameHost* render_frame_host,
                             bool is_reload,
                             DialogClosedCallback callback) override;
  void CancelDialogs(content::WebContents* web_contents,
                     bool reset_state) override;

  // A frame of the page's compositor output from its view bridge: with
  // remote Core Animation on (default), a remote CAContext id hosted by the
  // app's CALayerHost; with `--notolibra-frame-source=iosurface`, one
  // IOSurface per display frame.
  void OnRemoteLayerFrame(gfx::CALayerParams params);
  void OnCompositorFrame(const gfx::CALayerParams& params);

  // viz::mojom::FrameSinkVideoConsumer:
  void OnFrameCaptured(
      media::mojom::VideoBufferHandlePtr data,
      media::mojom::VideoFrameInfoPtr info,
      const gfx::Rect& content_rect,
      mojo::PendingRemote<viz::mojom::FrameSinkVideoConsumerFrameCallbacks>
          callbacks) override;
  void OnNewCaptureVersion(
      const media::CaptureVersion& capture_version) override {}
  void OnFrameWithEmptyRegionCapture() override {}
  void OnStopped() override {}
  void OnLog(const std::string& message) override;

  base::WeakPtr<Tab> GetWeakPtr() { return weak_factory_.GetWeakPtr(); }
  bool can_launch_external_protocol() const {
    return can_launch_external_protocol_;
  }
  void ConsumeExternalProtocolAllowance() {
    can_launch_external_protocol_ = false;
  }
  bool external_protocol_pending() const { return external_protocol_pending_; }
  void SetExternalProtocolPending(bool pending) {
    external_protocol_pending_ = pending;
  }

 private:
  // Offers `new_handle`, a page opened from this one, to the app as a new
  // tab (NE_UI_NEW_TAB); the app adopts it or it closes.
  void OfferNewTab(ne_tab* new_handle,
                   const GURL& url,
                   WindowOpenDisposition disposition);
  struct HeldFrame {
    base::apple::ScopedCFTypeRef<IOSurfaceRef> surface;
    // Bound for the capturer's frames, which go back to its pool.
    mojo::Remote<viz::mojom::FrameSinkVideoConsumerFrameCallbacks> callbacks;
  };

  // Whether frames come from Viz's video capturer (`--notolibra-frame-source=capture`
  // or per-tab `ne_tab_set_capture(true)`).
  bool NeedsVideoCapturer() const;
  // Hands the app the compositor's last frame again (a new presenter).
  void PresentRemoteLayerFrame(base::TimeTicks produced);
  void PresentCompositorFrame(base::TimeTicks produced);
  void Deliver(HeldFrame frame,
               const gfx::Rect& content_rect,
               float scale_factor,
               base::TimeTicks produced);

  // (Re)starts capture if the page's view changed (cross-process navigations
  // swap it) and a presenter is set.
  // Shared by both constructors.
  void Init();
  void OnMediaPermissionsResult(
      const content::MediaStreamRequest& request,
      content::MediaResponseCallback callback,
      const std::vector<content::PermissionResult>& results);
  void CompleteMediaAccessRequest(const content::MediaStreamRequest& request,
                                  content::MediaResponseCallback callback,
                                  bool audio_os_checked,
                                  bool video_os_checked);
  void RunContextCommand(int command,
                         content::GlobalRenderFrameHostId frame,
                         const content::ContextMenuParams& params);
  void FaviconDownloaded(int id,
                         int http_status_code,
                         const GURL& image_url,
                         const std::vector<SkBitmap>& bitmaps,
                         const std::vector<gfx::Size>& sizes);
  void EnsureCapture();
  void ApplySize();
  void NotifyNavigationState();
  void NotifySecurityState();
  void NotifyLoadEvent(content::RenderFrameHost* frame,
                       ne_load_event_kind kind,
                       const GURL& url);
  // Paint holding across navigations (ne_presenter.on_frame): from a main
  // frame's cross-document commit until the new document's first
  // contentful paint, its frames aren't delivered, and the app keeps a copy
  // of the frame it showed. Without holding, the app was given the new
  // view's first frames: its compositor's background (the new document's
  // white base, before it paints), and a page that paints late showed
  // white until it did.
  void BeginHold(int64_t navigation_id);
  void EndHold(const char* why);
  // ne_presenter.on_first_paint.
  void NotifyFirstPaint();
  // Ends the hold once the page finished loading and its latest frame isn't
  // blank (a page that never paints contentful content).
  void MaybeEndHoldAfterLoad();
  // Whether the display frame at `frame_time` has the page renderer's
  // content, and whether the latest shows the reported first paint.
  bool RendererDrawnInto(base::TimeTicks frame_time) const;
  bool FrameShowsPaint() const;
  // The view's colour and the documents the engine makes.
  void ApplySurfaceColor(content::RenderWidgetHostView* view);
  std::string ErrorPageHtml(content::NavigationHandle* navigation) const;
  std::string BlankPageScript() const;

  // ne_ui_delegate.on_pdf.
  void NotifyPdf(const PdfSaver& saver, ne_pdf_event_kind kind);
  // A main-frame document committed: the PDF it shows (0: none) stays, and
  // the others' saving stops.
  void PdfDocumentCommitted(uint64_t shown_pdf);

  // Puts a view bridge on the page's view if it has none yet.
  void EnsureViewBridge();
  // Forgets bridges whose view went away while their widget stayed (a
  // crashed renderer's): a reload gives the widget a new view.
  void DropStaleBridges();
  ViewBridge* current_bridge();
  // The frame `id` names (0: the main frame), or null.
  content::RenderFrameHost* FindFrame(ne_frame_id id);

  raw_ptr<ne_tab> handle_;
  const uint64_t id_;
  std::unique_ptr<content::WebContents> web_contents_;
  bool fullscreen_ = false;
  bool visible_ = true;
  bool capture_requested_ = false;
  ne_presenter presenter_ = {};
  bool has_presenter_ = false;
  gfx::Size size_{800, 600};
  gfx::PointF last_pointer_;
  double scale_factor_ = 2.0;

  std::unique_ptr<viz::ClientFrameSinkVideoCapturer> capturer_;
  raw_ptr<content::RenderWidgetHostView> captured_view_ = nullptr;
  base::ScopedClosureRunner capture_handle_;
  uint64_t next_frame_id_ = 1;
  std::map<uint64_t, HeldFrame> held_frames_;
  // The compositor's last frame, for a presenter set later.
  uint32_t last_remote_context_id_ = 0;
  uint32_t last_delivered_context_id_ = 0;
  std::deque<base::apple::ScopedMachSendRight> ca_context_fence_ports_;
  base::apple::ScopedCFTypeRef<IOSurfaceRef> last_output_;
  gfx::Size last_output_size_;
  float last_output_scale_ = 2.f;
  base::TimeTicks last_output_time_;
  // The frame last delivered, its content and scale (the hold copies it).
  base::apple::ScopedCFTypeRef<IOSurfaceRef> last_delivered_;
  gfx::Rect last_delivered_content_;
  float last_delivered_scale_ = 2.f;

  // The app's surface colour (opaque ARGB), 0 for none.
  uint32_t surface_color_ = 0;
  // Paint holding (BeginHold): a new tab holds until its first page paints.
  bool holding_ = true;
  // The held navigation has committed (paints before that are the old
  // document's).
  bool hold_committed_ = false;
  int64_t hold_navigation_ = 0;
  base::TimeTicks hold_started_;
  base::OneShotTimer hold_timeout_;
  // The held document's first contentful paint (its presentation time),
  // until a frame showing it arrives.
  std::optional<base::TimeTicks> hold_paint_time_;
  base::OneShotTimer hold_paint_wait_;
  // When the held page finished loading (null: not yet).
  base::TimeTicks hold_loaded_at_;
  base::OneShotTimer hold_load_grace_;
  // When a frame of the page's renderer last activated (OnRendererFrame).
  base::TimeTicks renderer_frame_time_;
  bool logged_unexpected_buffer_ = false;
  // One bridge per page view still alive (pages in the back-forward cache
  // keep theirs), by widget.
  std::map<content::RenderWidgetHost*, std::unique_ptr<ViewBridge>> bridges_;
  // PDFs main-frame navigations opened (StartPdf), by id, with their file
  // names; and which navigation opened each.
  struct Pdf {
    Pdf();
    Pdf(Pdf&&);
    Pdf& operator=(Pdf&&);
    ~Pdf();
    std::unique_ptr<PdfSaver> saver;
    std::string file_name;
  };
  std::map<uint64_t, Pdf> pdfs_;
  std::map<int64_t, uint64_t> pdf_navigations_;
  // Whether the app consumed the console message the observer saw last; the
  // delegate's DidAddMessageToConsole, called right after, returns it.
  bool console_consumed_ = false;
  // External-protocol anti-flood state: reset on browser-initiated primary
  // navigation or user interaction (never renderer-initiated navigations).
  bool can_launch_external_protocol_ = true;
  bool external_protocol_pending_ = false;
  // True only when the current primary main document is a browser-initiated
  // about:blank (so SetSurfaceColor does not mutate renderer-opened popups).
  bool is_browser_blank_ = false;
  int js_dialog_count_ = 0;

  base::WeakPtrFactory<Tab> weak_factory_{this};
};

}  // namespace notolibra

#endif  // NOTOLIBRA_ENGINE_TAB_H_
