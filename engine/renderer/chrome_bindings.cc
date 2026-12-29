// Copyright 2026 The Notolibra Authors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "notolibra/engine/renderer/chrome_bindings.h"

#include <string>
#include <string_view>

#include "base/time/time.h"
#include "content/public/renderer/chrome_object_extensions_utils.h"
#include "net/http/http_connection_info.h"
#include "third_party/blink/public/platform/web_url_response.h"
#include "third_party/blink/public/web/web_document_loader.h"
#include "third_party/blink/public/web/web_local_frame.h"
#include "third_party/blink/public/web/web_navigation_type.h"
#include "third_party/blink/public/web/web_performance_metrics_for_reporting.h"
#include "v8/include/v8-context.h"
#include "v8/include/v8-function.h"
#include "v8/include/v8-isolate.h"
#include "v8/include/v8-microtask-queue.h"
#include "v8/include/v8-object.h"
#include "v8/include/v8-primitive.h"

namespace notolibra {

namespace {

constexpr int kTransitionLink = 0;
constexpr int kTransitionForwardBack = 6;
constexpr int kTransitionOther = 15;
constexpr int kTransitionReload = 16;

v8::Local<v8::String> V8Key(v8::Isolate* isolate, std::string_view key) {
  return v8::String::NewFromUtf8(isolate, key.data(),
                                 v8::NewStringType::kInternalized, key.size())
      .ToLocalChecked();
}

v8::Local<v8::String> V8Str(v8::Isolate* isolate, std::string_view value) {
  return v8::String::NewFromUtf8(isolate, value.data(),
                                 v8::NewStringType::kNormal, value.size())
      .ToLocalChecked();
}

std::string_view NavigationTypeName(blink::WebNavigationType nav_type) {
  switch (nav_type) {
    case blink::kWebNavigationTypeLinkClicked:
      return "LinkClicked";
    case blink::kWebNavigationTypeFormSubmitted:
      return "FormSubmitted";
    case blink::kWebNavigationTypeBackForward:
    case blink::kWebNavigationTypeRestore:
      return "BackForward";
    case blink::kWebNavigationTypeReload:
      return "Reload";
    case blink::kWebNavigationTypeFormResubmittedBackForward:
    case blink::kWebNavigationTypeFormResubmittedReload:
      return "Resubmitted";
    case blink::kWebNavigationTypeOther:
      return "Other";
  }
  return "Other";
}

int CsiTransitionType(blink::WebNavigationType nav_type) {
  switch (nav_type) {
    case blink::kWebNavigationTypeLinkClicked:
    case blink::kWebNavigationTypeFormSubmitted:
    case blink::kWebNavigationTypeFormResubmittedBackForward:
    case blink::kWebNavigationTypeFormResubmittedReload:
      return kTransitionLink;
    case blink::kWebNavigationTypeBackForward:
    case blink::kWebNavigationTypeRestore:
      return kTransitionForwardBack;
    case blink::kWebNavigationTypeReload:
      return kTransitionReload;
    case blink::kWebNavigationTypeOther:
      return kTransitionOther;
  }
  return kTransitionOther;
}

void EmptySetter(v8::Local<v8::Name> name,
                 v8::Local<v8::Value> value,
                 const v8::PropertyCallbackInfo<v8::Boolean>& info) {}

void ConstantGetter(v8::Local<v8::Name> name,
                    const v8::PropertyCallbackInfo<v8::Value>& info) {
  info.GetReturnValue().Set(info.Data());
}

void LoadTimesCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  blink::WebLocalFrame* frame = blink::WebLocalFrame::FrameForCurrentContext();
  if (!frame) {
    info.GetReturnValue().Set(v8::Null(isolate));
    return;
  }
  blink::WebDocumentLoader* loader = frame->GetDocumentLoader();
  if (!loader) {
    info.GetReturnValue().Set(v8::Null(isolate));
    return;
  }
  const blink::WebURLResponse& response = loader->GetWebResponse();
  blink::WebPerformanceMetricsForReporting perf =
      frame->PerformanceMetricsForReporting();

  const double request_time = perf.NavigationStart();
  const double start_load_time = perf.NavigationStart();
  const double commit_load_time = perf.ResponseStart();
  const double finish_doc_time = perf.DomContentLoadedEventEnd();
  const double finish_load_time = perf.LoadEventEnd();
  const double first_paint_time = perf.FirstPaint();
  const std::string_view nav_type =
      NavigationTypeName(loader->GetNavigationType());
  const bool was_spdy = response.WasFetchedViaSPDY();
  const bool was_alpn = response.WasAlpnNegotiated();
  const std::string alpn_proto = response.AlpnNegotiatedProtocol().Utf8();
  const bool was_alt = response.WasAlternateProtocolAvailable();
  const std::string_view conn_info =
      net::HttpConnectionInfoToString(response.ConnectionInfo());

  v8::Local<v8::Context> ctx = isolate->GetCurrentContext();
  v8::Local<v8::Object> out = v8::Object::New(isolate);
  auto define = [&](std::string_view name, v8::Local<v8::Value> value) {
    return out
        ->SetNativeDataProperty(ctx, V8Key(isolate, name), ConstantGetter,
                                EmptySetter, value)
        .FromMaybe(false);
  };
  if (!define("requestTime", v8::Number::New(isolate, request_time)) ||
      !define("startLoadTime", v8::Number::New(isolate, start_load_time)) ||
      !define("commitLoadTime", v8::Number::New(isolate, commit_load_time)) ||
      !define("finishDocumentLoadTime",
              v8::Number::New(isolate, finish_doc_time)) ||
      !define("finishLoadTime", v8::Number::New(isolate, finish_load_time)) ||
      !define("firstPaintTime", v8::Number::New(isolate, first_paint_time)) ||
      !define("firstPaintAfterLoadTime", v8::Number::New(isolate, 0.0)) ||
      !define("navigationType", V8Str(isolate, nav_type)) ||
      !define("wasFetchedViaSpdy", v8::Boolean::New(isolate, was_spdy)) ||
      !define("wasNpnNegotiated", v8::Boolean::New(isolate, was_alpn)) ||
      !define("npnNegotiatedProtocol", V8Str(isolate, alpn_proto)) ||
      !define("wasAlternateProtocolAvailable",
              v8::Boolean::New(isolate, was_alt)) ||
      !define("connectionInfo", V8Str(isolate, conn_info))) {
    info.GetReturnValue().Set(v8::Null(isolate));
    return;
  }
  info.GetReturnValue().Set(out);
}

void CsiCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  blink::WebLocalFrame* frame = blink::WebLocalFrame::FrameForCurrentContext();
  if (!frame) {
    info.GetReturnValue().Set(v8::Null(isolate));
    return;
  }
  blink::WebDocumentLoader* loader = frame->GetDocumentLoader();
  if (!loader) {
    info.GetReturnValue().Set(v8::Null(isolate));
    return;
  }
  blink::WebPerformanceMetricsForReporting perf =
      frame->PerformanceMetricsForReporting();
  const base::Time now = base::Time::Now();
  const base::Time start =
      base::Time::FromSecondsSinceUnixEpoch(perf.NavigationStart());
  const base::Time dcl =
      base::Time::FromSecondsSinceUnixEpoch(perf.DomContentLoadedEventEnd());
  const base::TimeDelta page = now - start;
  const int tran = CsiTransitionType(loader->GetNavigationType());

  v8::Local<v8::Context> ctx = isolate->GetCurrentContext();
  v8::Local<v8::Object> out = v8::Object::New(isolate);
  auto define = [&](std::string_view name, v8::Local<v8::Value> value) {
    return out
        ->SetNativeDataProperty(ctx, V8Key(isolate, name), ConstantGetter,
                                EmptySetter, value)
        .FromMaybe(false);
  };
  if (!define("startE",
              v8::Number::New(isolate, start.InMillisecondsSinceUnixEpoch())) ||
      !define("onloadT",
              v8::Number::New(isolate, dcl.InMillisecondsSinceUnixEpoch())) ||
      !define("pageT", v8::Number::New(isolate, page.InMillisecondsF())) ||
      !define("tran", v8::Number::New(isolate, tran))) {
    info.GetReturnValue().Set(v8::Null(isolate));
    return;
  }
  info.GetReturnValue().Set(out);
}

void AppGetDetailsCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  info.GetReturnValue().Set(v8::Null(info.GetIsolate()));
}

void AppGetIsInstalledCallback(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  info.GetReturnValue().Set(v8::Boolean::New(info.GetIsolate(), false));
}

void AppInstallStateMicrotask(const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  v8::Local<v8::Context> ctx = isolate->GetCurrentContext();
  if (info.Data()->IsFunction()) {
    v8::Local<v8::Value> arg = V8Str(isolate, "not_installed");
    std::ignore = info.Data().As<v8::Function>()->Call(
        ctx, v8::Undefined(isolate), 1, &arg);
  }
}

void AppInstallStateCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  if (info.Length() < 1 || !info[0]->IsFunction()) {
    return;
  }
  v8::Isolate* isolate = info.GetIsolate();
  v8::Local<v8::Context> ctx = isolate->GetCurrentContext();
  v8::Local<v8::Function> task;
  if (v8::Function::New(ctx, AppInstallStateMicrotask, info[0]).ToLocal(&task)) {
    if (v8::MicrotaskQueue* queue = ctx->GetMicrotaskQueue()) {
      queue->EnqueueMicrotask(isolate, task);
    }
  }
}

void AppRunningStateCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  info.GetReturnValue().Set(V8Str(info.GetIsolate(), "cannot_run"));
}

}  // namespace

void InstallChromeBindings(v8::Local<v8::Context> context) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  if (!isolate || context.IsEmpty()) {
    return;
  }
  v8::HandleScope handle_scope(isolate);
  v8::MicrotasksScope microtasks_scope(
      isolate, context->GetMicrotaskQueue(),
      v8::MicrotasksScope::kDoNotRunMicrotasks);
  v8::Context::Scope context_scope(context);

  v8::Local<v8::Object> chrome =
      content::GetOrCreateChromeObject(isolate, context);

  // chrome.loadTimes() and chrome.csi()
  v8::Local<v8::Function> load_times_fn;
  if (v8::Function::New(context, LoadTimesCallback).ToLocal(&load_times_fn)) {
    std::ignore = chrome->CreateDataProperty(context, V8Key(isolate, "loadTimes"),
                                             load_times_fn);
  }
  v8::Local<v8::Function> csi_fn;
  if (v8::Function::New(context, CsiCallback).ToLocal(&csi_fn)) {
    std::ignore =
        chrome->CreateDataProperty(context, V8Key(isolate, "csi"), csi_fn);
  }

  // chrome.app
  v8::Local<v8::Object> app = v8::Object::New(isolate);
  std::ignore = app->SetNativeDataProperty(
      context, V8Key(isolate, "isInstalled"), ConstantGetter, EmptySetter,
      v8::Boolean::New(isolate, false));

  v8::Local<v8::Object> install_state = v8::Object::New(isolate);
  std::ignore = install_state->CreateDataProperty(
      context, V8Key(isolate, "DISABLED"), V8Str(isolate, "disabled"));
  std::ignore = install_state->CreateDataProperty(
      context, V8Key(isolate, "INSTALLED"), V8Str(isolate, "installed"));
  std::ignore = install_state->CreateDataProperty(
      context, V8Key(isolate, "NOT_INSTALLED"), V8Str(isolate, "not_installed"));
  std::ignore = app->CreateDataProperty(context, V8Key(isolate, "InstallState"),
                                        install_state);

  v8::Local<v8::Object> running_state = v8::Object::New(isolate);
  std::ignore = running_state->CreateDataProperty(
      context, V8Key(isolate, "CANNOT_RUN"), V8Str(isolate, "cannot_run"));
  std::ignore = running_state->CreateDataProperty(
      context, V8Key(isolate, "READY_TO_RUN"), V8Str(isolate, "ready_to_run"));
  std::ignore = running_state->CreateDataProperty(
      context, V8Key(isolate, "RUNNING"), V8Str(isolate, "running"));
  std::ignore = app->CreateDataProperty(context, V8Key(isolate, "RunningState"),
                                        running_state);

  auto set_fn = [&](std::string_view name, v8::FunctionCallback cb) {
    v8::Local<v8::Function> fn;
    if (v8::Function::New(context, cb).ToLocal(&fn)) {
      std::ignore = app->CreateDataProperty(context, V8Key(isolate, name), fn);
    }
  };
  set_fn("getDetails", AppGetDetailsCallback);
  set_fn("getIsInstalled", AppGetIsInstalledCallback);
  set_fn("installState", AppInstallStateCallback);
  set_fn("runningState", AppRunningStateCallback);

  std::ignore = chrome->CreateDataProperty(context, V8Key(isolate, "app"), app);
}

}  // namespace notolibra
