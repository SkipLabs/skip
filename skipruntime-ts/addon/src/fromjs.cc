
#include <utility>

#include "common.h"

// testCloseSession

namespace skipruntime {

using skbinding::CallJSFunction;
using skbinding::CallJSNullableFunction;
using skbinding::CallJSNullableStringFunction;
using skbinding::CallJSNumberFunction;
using skbinding::CallJSStringFunction;
using skbinding::CallJSVoidFunction;
using skbinding::ForwardNapiErrorToSkip;
using skbinding::FromSKString;
using skbinding::ThrowSkipExternalError;

/* Persistent reference to the JS object holding all the user's
   callbacks Skip can invoke from native code. Initialized once at startup
   via SetFromJSBinding, then used for each Skip -> JS call. */

static Napi::ObjectReference kExternFunctions;

void SetFromJSBinding(Napi::Env /*env*/, Napi::Object externFunctions) {
  kExternFunctions = Napi::Persistent(externFunctions);
  kExternFunctions.SuppressDestruct();
}

// Guard every Skip -> JS extern "C" callback so kExternFunctions is checked
// before use and no Napi::Error from arg marshaling or callback dispatch can
// unwind across the Skip FFI boundary without being converted into a Skip
// ExternalException.
template <typename Fn>
static auto RunFromJS(Fn&& fn)
    -> decltype(fn(std::declval<Napi::Env>(), std::declval<Napi::Object>())) {
  if (kExternFunctions.IsEmpty()) {
    ThrowSkipExternalError("FromJS binding not initialized");
  }
  Napi::Env env = kExternFunctions.Env();
  Napi::HandleScope scope(env);
  try {
    Napi::Object externFunctions = kExternFunctions.Value();
    return fn(env, externFunctions);
  } catch (const Napi::Error& e) {
    ForwardNapiErrorToSkip(env, e);
  }
}

extern "C" {

/* Error / context plumbing. */

double SkipRuntime_getErrorHdl(SKException exn) {
  return RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {Napi::External<void>::New(env, exn)};
    return CallJSNumberFunction(env, externFunctions, "SkipRuntime_getErrorHdl",
                                args);
  });
}

void SkipRuntime_pushContext(SKContext context) {
  RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {Napi::External<void>::New(env, context)};
    CallJSVoidFunction(env, externFunctions, "SkipRuntime_pushContext", args);
  });
}

void SkipRuntime_popContext() {
  RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    CallJSVoidFunction(env, externFunctions, "SkipRuntime_popContext", {});
  });
}

void* SkipRuntime_getContext() {
  return RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    return CallJSNullableFunction(env, externFunctions,
                                  "SkipRuntime_getContext", {});
  });
}

void* SkipRuntime_getFork() {
  return RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    return CallJSNullableStringFunction(env, externFunctions,
                                        "SkipRuntime_getFork", {});
  });
}

uint32_t SkipRuntime_getChangeManager() {
  return RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    return (uint32_t)CallJSNumberFunction(env, externFunctions,
                                          "SkipRuntime_getChangeManager", {});
  });
}

/* Mapper callbacks. */

CJArray SkipRuntime_Mapper__mapEntry(uint32_t mapperId, CJSON key,
                                     SKNonEmptyIterator values) {
  return RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {
        Napi::Number::New(env, mapperId),
        Napi::External<void>::New(env, key),
        Napi::External<void>::New(env, values),
    };
    return CallJSFunction(env, externFunctions, "SkipRuntime_Mapper__mapEntry",
                          args);
  });
}

CJObject SkipRuntime_Mapper__getInfo(uint32_t mapperId) {
  return RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {
        Napi::Number::New(env, mapperId),
    };
    return CallJSFunction(env, externFunctions, "SkipRuntime_Mapper__getInfo",
                          args);
  });
}

uint32_t SkipRuntime_Mapper__isEquals(uint32_t mapperId, uint32_t otherId) {
  return RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {
        Napi::Number::New(env, mapperId),
        Napi::Number::New(env, otherId),
    };
    return (uint32_t)CallJSNumberFunction(env, externFunctions,
                                          "SkipRuntime_Mapper__isEquals", args);
  });
}

void SkipRuntime_deleteMapper(uint32_t mapperId) {
  RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {Napi::Number::New(env, mapperId)};
    CallJSVoidFunction(env, externFunctions, "SkipRuntime_deleteMapper", args);
  });
}

/* AsyncFunction callbacks. */

CJObject SkipRuntime_AsyncFunction__getInfo(uint32_t fnId) {
  return RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {
        Napi::Number::New(env, fnId),
    };
    return CallJSFunction(env, externFunctions,
                          "SkipRuntime_AsyncFunction__getInfo", args);
  });
}

/* AsyncCache callbacks. */

CJSON SkipRuntime_AsyncCache__get(char* callId) {
  if (callId == nullptr) {
    return nullptr;
  }
  return RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {FromSKString(env, callId)};
    return CallJSNullableFunction(env, externFunctions,
                                  "SkipRuntime_AsyncCache__get", args);
  });
}

/* LazyCompute callbacks. */

CJSON SkipRuntime_LazyCompute__compute(uint32_t lazyComputeId, char* self,
                                       CJSON key) {
  return RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {
        Napi::Number::New(env, lazyComputeId),
        FromSKString(env, self),
        Napi::External<void>::New(env, key),
    };
    return CallJSFunction(env, externFunctions,
                          "SkipRuntime_LazyCompute__compute", args);
  });
}

CJObject SkipRuntime_LazyCompute__getInfo(uint32_t mapperId) {
  return RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {
        Napi::Number::New(env, mapperId),
    };
    return CallJSFunction(env, externFunctions,
                          "SkipRuntime_LazyCompute__getInfo", args);
  });
}

uint32_t SkipRuntime_LazyCompute__isEquals(uint32_t mapperId,
                                           uint32_t otherId) {
  return RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {
        Napi::Number::New(env, mapperId),
        Napi::Number::New(env, otherId),
    };
    return (uint32_t)CallJSNumberFunction(
        env, externFunctions, "SkipRuntime_LazyCompute__isEquals", args);
  });
}

void SkipRuntime_deleteLazyCompute(uint32_t lazyComputeId) {
  RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {Napi::Number::New(env, lazyComputeId)};
    CallJSVoidFunction(env, externFunctions, "SkipRuntime_deleteLazyCompute",
                       args);
  });
}

/* Resource callbacks. */

char* SkipRuntime_Resource__instantiate(uint32_t resourceId,
                                        CJObject collections) {
  return RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {
        Napi::Number::New(env, resourceId),
        Napi::External<void>::New(env, collections),
    };
    return CallJSStringFunction(env, externFunctions,
                                "SkipRuntime_Resource__instantiate", args);
  });
}

void SkipRuntime_deleteResource(uint32_t resourceId) {
  RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {Napi::Number::New(env, resourceId)};
    CallJSVoidFunction(env, externFunctions, "SkipRuntime_deleteResource",
                       args);
  });
}

/* Service definition callbacks. */

void SkipRuntime_deleteService(uint32_t serviceId) {
  RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {Napi::Number::New(env, serviceId)};
    CallJSVoidFunction(env, externFunctions, "SkipRuntime_deleteService", args);
  });
}

CJSON SkipRuntime_callGCConfigProvider() {
  return RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {};
    return CallJSFunction(env, externFunctions,
                          "SkipRuntime_callGCConfigProvider", args);
  });
}

double SkipRuntime_ServiceDefinition__subscribe(uint32_t serviceId,
                                                char* collection,
                                                char* supplier, char* sessionId,
                                                char* resource,
                                                CJObject params) {
  return RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {
        Napi::Number::New(env, serviceId),
        FromSKString(env, collection),
        FromSKString(env, supplier),
        FromSKString(env, sessionId),
        FromSKString(env, resource),
        Napi::External<void>::New(env, params),
    };
    return CallJSNumberFunction(
        env, externFunctions, "SkipRuntime_ServiceDefinition__subscribe", args);
  });
}

void SkipRuntime_ServiceDefinition__unsubscribe(uint32_t serviceId,
                                                char* supplier,
                                                char* sessionId) {
  RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {
        Napi::Number::New(env, serviceId),
        FromSKString(env, supplier),
        FromSKString(env, sessionId),
    };
    CallJSVoidFunction(env, externFunctions,
                       "SkipRuntime_ServiceDefinition__unsubscribe", args);
  });
}

double SkipRuntime_ServiceDefinition__shutdown(uint32_t serviceId) {
  return RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {Napi::Number::New(env, serviceId)};
    return CallJSNumberFunction(
        env, externFunctions, "SkipRuntime_ServiceDefinition__shutdown", args);
  });
}

CJArray SkipRuntime_ServiceDefinition__inputs(uint32_t serviceId) {
  return RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {
        Napi::Number::New(env, serviceId),
    };
    return CallJSFunction(env, externFunctions,
                          "SkipRuntime_ServiceDefinition__inputs", args);
  });
}

CJArray SkipRuntime_ServiceDefinition__initialData(uint32_t serviceId,
                                                   char* input) {
  return RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {
        Napi::Number::New(env, serviceId),
        FromSKString(env, input),
    };
    return CallJSFunction(env, externFunctions,
                          "SkipRuntime_ServiceDefinition__initialData", args);
  });
}

CJArray SkipRuntime_ServiceDefinition__resources(uint32_t serviceId) {
  return RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {
        Napi::Number::New(env, serviceId),
    };
    return CallJSFunction(env, externFunctions,
                          "SkipRuntime_ServiceDefinition__resources", args);
  });
}

SKResource SkipRuntime_ServiceDefinition__buildResource(uint32_t serviceId,
                                                        char* resource,
                                                        CJObject params) {
  return RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {
        Napi::Number::New(env, serviceId),
        FromSKString(env, resource),
        Napi::External<void>::New(env, params),
    };
    return CallJSFunction(env, externFunctions,
                          "SkipRuntime_ServiceDefinition__buildResource", args);
  });
}

CJObject SkipRuntime_ServiceDefinition__createGraph(uint32_t serviceId,
                                                    CJObject collections) {
  return RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {
        Napi::Number::New(env, serviceId),
        Napi::External<void>::New(env, collections),
    };
    return CallJSFunction(env, externFunctions,
                          "SkipRuntime_ServiceDefinition__createGraph", args);
  });
}

/* ChangeManager callbacks. */

uint32_t SkipRuntime_ChangeManager__needInputReload(uint32_t serviceId,
                                                    char* name) {
  return RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {Napi::Number::New(env, serviceId),
                                    FromSKString(env, name)};
    return (uint32_t)CallJSNumberFunction(
        env, externFunctions, "SkipRuntime_ChangeManager__needInputReload",
        args);
  });
}

uint32_t SkipRuntime_ChangeManager__needResourceReload(uint32_t serviceId,
                                                       char* name) {
  return RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {Napi::Number::New(env, serviceId),
                                    FromSKString(env, name)};
    return (uint32_t)CallJSNumberFunction(
        env, externFunctions, "SkipRuntime_ChangeManager__needResourceReload",
        args);
  });
}

uint32_t SkipRuntime_ChangeManager__needExternalServiceReload(
    uint32_t serviceId, char* name, char* resource) {
  return RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {Napi::Number::New(env, serviceId),
                                    FromSKString(env, name),
                                    FromSKString(env, resource)};
    return (uint32_t)CallJSNumberFunction(
        env, externFunctions,
        "SkipRuntime_ChangeManager__needExternalServiceReload", args);
  });
}

/* Notifier callbacks. */

void SkipRuntime_Notifier__subscribed(uint32_t notifierId) {
  RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {Napi::Number::New(env, notifierId)};
    CallJSVoidFunction(env, externFunctions, "SkipRuntime_Notifier__subscribed",
                       args);
  });
}

void SkipRuntime_Notifier__notify(uint32_t notifierId, CJArray values,
                                  char* watermark, uint32_t updates) {
  RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {
        Napi::Number::New(env, notifierId),
        Napi::External<void>::New(env, values),
        FromSKString(env, watermark),
        Napi::Number::New(env, updates),
    };
    CallJSVoidFunction(env, externFunctions, "SkipRuntime_Notifier__notify",
                       args);
  });
}

void SkipRuntime_Notifier__close(uint32_t notifierId) {
  RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {Napi::Number::New(env, notifierId)};
    CallJSVoidFunction(env, externFunctions, "SkipRuntime_Notifier__close",
                       args);
  });
}

void SkipRuntime_deleteNotifier(uint32_t notifierId) {
  RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {Napi::Number::New(env, notifierId)};
    CallJSVoidFunction(env, externFunctions, "SkipRuntime_deleteNotifier",
                       args);
  });
}

/* Reducer callbacks. */

CJSON SkipRuntime_Reducer__init(uint32_t reducerId) {
  return RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {
        Napi::Number::New(env, reducerId),
    };
    return CallJSFunction(env, externFunctions, "SkipRuntime_Reducer__init",
                          args);
  });
}

CJSON SkipRuntime_Reducer__add(uint32_t reducerId, CJSON acc, CJSON value) {
  return RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {
        Napi::Number::New(env, reducerId),
        Napi::External<void>::New(env, acc),
        Napi::External<void>::New(env, value),
    };
    return CallJSFunction(env, externFunctions, "SkipRuntime_Reducer__add",
                          args);
  });
}

CJSON SkipRuntime_Reducer__remove(uint32_t reducerId, CJSON acc, CJSON value) {
  return RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {
        Napi::Number::New(env, reducerId),
        Napi::External<void>::New(env, acc),
        Napi::External<void>::New(env, value),
    };
    return CallJSNullableFunction(env, externFunctions,
                                  "SkipRuntime_Reducer__remove", args);
  });
}

uint32_t SkipRuntime_Reducer__isEquals(uint32_t reducerId, uint32_t otherId) {
  return RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {
        Napi::Number::New(env, reducerId),
        Napi::Number::New(env, otherId),
    };
    return (uint32_t)CallJSNumberFunction(
        env, externFunctions, "SkipRuntime_Reducer__isEquals", args);
  });
}

CJObject SkipRuntime_Reducer__getInfo(uint32_t reducerId) {
  return RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {
        Napi::Number::New(env, reducerId),
    };
    return CallJSFunction(env, externFunctions, "SkipRuntime_Reducer__getInfo",
                          args);
  });
}

void SkipRuntime_deleteReducer(uint32_t reducerId) {
  RunFromJS([&](Napi::Env env, Napi::Object externFunctions) {
    std::vector<napi_value> args = {Napi::Number::New(env, reducerId)};
    CallJSVoidFunction(env, externFunctions, "SkipRuntime_deleteReducer", args);
  });
}
}  // extern "C"

}  // namespace skipruntime
