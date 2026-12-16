
#include "common.h"

#include <functional>  // obsolete since <napi.h> include it
#include <iostream>
#include <sstream>

#define SKCONTEXT void*

namespace skbinding {

extern "C" {
typedef struct sk_gc_frame {
  struct sk_gc_frame* prev;
  uint32_t count;
  uint32_t reserved;
  void* roots[];
} sk_gc_frame_t;

void SKIP_gc_push_frame(sk_gc_frame_t* frame, uint32_t count);
void SKIP_gc_pop_frame(sk_gc_frame_t* frame);
char* sk_get_exception_message(SKError skExn);
void sk_string_check_c_safe(char* str);
char* SkipRuntime_getExceptionMessage(SKError error);
char* SkipRuntime_getExceptionStack(SKError error);
char* SkipRuntime_getExceptionType(SKError error);
SKObstack SKIP_new_Obstack();
void SKIP_destroy_Obstack(SKObstack obstack);
char* sk_string_create(const char* buffer, uint32_t size);
uint32_t SKIP_String_byteSize(char* str);
}

// Stack-allocated shadow GC frame rooting up to N Skip heap pointers across
// C++/Skip allocations (e.g. sequential sk_string_create or Skip FFI calls).
// RAII ensures the frame is popped even when SkipRuntime_throwExternalException
// or a Skip helper unwinds via C++ exception.
template <uint32_t N>
struct GcRootFrame {
  struct {
    sk_gc_frame_t hdr;
    void* roots[N];
  } storage;

  GcRootFrame() {
    for (uint32_t i = 0; i < N; i++) {
      storage.roots[i] = nullptr;
    }
    SKIP_gc_push_frame(&storage.hdr, N);
  }
  ~GcRootFrame() {
    SKIP_gc_pop_frame(&storage.hdr);
  }
  GcRootFrame(const GcRootFrame&) = delete;
  GcRootFrame& operator=(const GcRootFrame&) = delete;

  void*& operator[](uint32_t i) {
    return storage.roots[i];
  }
};

// Register a C++ function as a named property on a JS object.
void AddFunction(Napi::Env env, Napi::Object handler, const char* name,
                 Napi::Function::Callback callback) {
  handler.Set(name, Napi::Function::New(env, callback, name));
}

// Call a static method on a global JS class (ex. JSON.stringify).
Napi::Value CallGlobalStaticMethod(Napi::Env env, const char* className,
                                   const char* methodName,
                                   const std::vector<napi_value>& args) {
  Napi::Object global = env.Global();
  Napi::Object classRef = global.Get(className).As<Napi::Object>();
  Napi::Function method = classRef.Get(methodName).As<Napi::Function>();
  return method.Call(classRef, args);
}

// Print a JS value to stdout with a prefix.
void Print(Napi::Env /*env*/, const char* prefix, Napi::Value value) {
  std::string val = value.ToString().Utf8Value();
  std::cout << prefix << ": " << val << std::endl;
}

// Convert any JS value to a Skip string, using JS coercion if needed.
// Uses the full std::string length (not strlen), so embedded NUL bytes are
// preserved rather than truncated.
char* ToSKString(Napi::Value value) {
  std::string cppStr = value.ToString().Utf8Value();
  return sk_string_create(cppStr.c_str(), cppStr.size());
}

// Serialize a JS value to its JSON string representation.
Napi::Value JSONStringify(Napi::Env env, Napi::Value value) {
  return CallGlobalStaticMethod(env, "JSON", "stringify", {value});
}

// Best-effort stringify: JSON.stringify throws on circular values, so fall
// back to a placeholder rather than let a C++ exception unwind through Skip.
static char* SafeStringifyToSK(Napi::Env env, Napi::Value value) {
  try {
    Napi::Value json = JSONStringify(env, value);
    return ToSKString(json);
  } catch (const Napi::Error&) {
    const char* fallback = "<unserializable exception value>";
    return sk_string_create(fallback, strlen(fallback));
  }
}

extern "C" {
[[noreturn]] void SkipRuntime_throwExternalException(char*, char*, char*);
}

/*
  Internal helper shared by SKTryCatch and SKTryCatchVoid.
  Converts a JS exception into a call to SkipRuntime_throwExternalException.
  N-API semantics, intentionally differing from the old V8 path:
  - an object with a string "stack" is treated as a native error;
  - the type is read from "name" (a subclass without its own name forwards
    "Error", not the constructor name);
  - a non-string message is JSON-stringified.
  Never returns.
*/
static Napi::Value SafeGetProp(Napi::Env env, Napi::Object obj,
                               const char* key) {
#ifdef NAPI_CPP_EXCEPTIONS
  try {
    Napi::Value val = obj.Get(key);
    if (env.IsExceptionPending()) {
      (void)env.GetAndClearPendingException();
      return env.Undefined();
    }
    return val;
  } catch (const Napi::Error&) {
    if (env.IsExceptionPending()) {
      (void)env.GetAndClearPendingException();
    }
    return env.Undefined();
  }
#else
  Napi::Value val = obj.Get(key);
  if (env.IsExceptionPending()) {
    (void)env.GetAndClearPendingException();
    return env.Undefined();
  }
  return val;
#endif
}

static std::string ExtractCauseChain(Napi::Env env, Napi::Object root,
                                     std::string& stackOut) {
  std::ostringstream msg;
  std::ostringstream stk;
  if (!stackOut.empty()) {
    stk << stackOut;
  }

  std::vector<Napi::ObjectReference> seen;
  seen.push_back(Napi::Persistent(root));
  Napi::Value cur = SafeGetProp(env, root, "cause");
  int depth = 0;

  while (!cur.IsUndefined() && !cur.IsNull() && depth < 32) {
    Napi::EscapableHandleScope scope(env);
    Napi::Value nextCur = env.Undefined();
    if (cur.IsObject()) {
      Napi::Object obj = cur.As<Napi::Object>();
      bool cyclic = false;
      for (const auto& prev : seen) {
        if (prev.Value().StrictEquals(obj)) {
          cyclic = true;
          break;
        }
      }
      if (cyclic) {
        msg << "\nCaused by: ... (cyclic cause)";
        break;
      }
      seen.push_back(Napi::Persistent(obj));

      Napi::Value nameVal = SafeGetProp(env, obj, "name");
      Napi::Value msgVal = SafeGetProp(env, obj, "message");
      Napi::Value stackVal = SafeGetProp(env, obj, "stack");

      msg << "\nCaused by: ";
      if (nameVal.IsString()) {
        std::string nameStr = nameVal.As<Napi::String>().Utf8Value();
        if (!nameStr.empty()) {
          msg << nameStr << ": ";
        }
      }
      if (msgVal.IsString()) {
        msg << msgVal.As<Napi::String>().Utf8Value();
      } else {
        char* s = SafeStringifyToSK(env, cur);
        msg.write(s, SKIP_String_byteSize(s));
      }
      if (stackVal.IsString()) {
        std::string s = stackVal.As<Napi::String>().Utf8Value();
        if (!s.empty()) {
          if (stk.tellp() > 0) stk << "\n";
          stk << "Caused by: " << s;
        }
      }
      nextCur = scope.Escape(SafeGetProp(env, obj, "cause"));
    } else if (cur.IsString()) {
      msg << "\nCaused by: " << cur.As<Napi::String>().Utf8Value();
      break;
    } else {
      char* s = SafeStringifyToSK(env, cur);
      msg << "\nCaused by: ";
      msg.write(s, SKIP_String_byteSize(s));
      break;
    }
    cur = nextCur;
    depth++;
  }
  stackOut = stk.str();
  return msg.str();
}

static void HandleJSException(Napi::Env env, Napi::Value exception) {
  if (exception.IsObject()) {
    Napi::Object jsObj = exception.As<Napi::Object>();
    Napi::Value stackVal = SafeGetProp(env, jsObj, "stack");
    if (stackVal.IsString()) {
      Napi::Value nameVal = SafeGetProp(env, jsObj, "name");
      Napi::Value messageVal = SafeGetProp(env, jsObj, "message");
      std::string typeStr = nameVal.IsString()
                                ? nameVal.As<Napi::String>().Utf8Value()
                                : std::string();
      std::string msgStr = messageVal.IsString()
                               ? messageVal.As<Napi::String>().Utf8Value()
                               : std::string();
      std::string stackStr = stackVal.As<Napi::String>().Utf8Value();
      msgStr += ExtractCauseChain(env, jsObj, stackStr);
      GcRootFrame<3> roots;
      roots[0] = sk_string_create(typeStr.c_str(), typeStr.size());
      roots[1] = sk_string_create(msgStr.c_str(), msgStr.size());
      roots[2] = sk_string_create(stackStr.c_str(), stackStr.size());
      SkipRuntime_throwExternalException(static_cast<char*>(roots[0]),
                                         static_cast<char*>(roots[1]),
                                         static_cast<char*>(roots[2]));
    }
    Napi::Value messageVal = SafeGetProp(env, jsObj, "message");
    std::string msgStr;
    if (messageVal.IsString()) {
      msgStr = messageVal.As<Napi::String>().Utf8Value();
    } else {
      char* s = SafeStringifyToSK(env, exception);
      msgStr.assign(s, SKIP_String_byteSize(s));
    }
    std::string stackStr;
    msgStr += ExtractCauseChain(env, jsObj, stackStr);
    GcRootFrame<3> roots;
    roots[0] = sk_string_create("", 0);
    roots[1] = sk_string_create(msgStr.c_str(), msgStr.size());
    roots[2] = sk_string_create(stackStr.c_str(), stackStr.size());
    SkipRuntime_throwExternalException(static_cast<char*>(roots[0]),
                                       static_cast<char*>(roots[1]),
                                       static_cast<char*>(roots[2]));
  } else if (exception.IsString()) {
    std::string msgStr = exception.As<Napi::String>().Utf8Value();
    GcRootFrame<2> roots;
    roots[0] = sk_string_create("", 0);
    roots[1] = sk_string_create(msgStr.c_str(), msgStr.size());
    SkipRuntime_throwExternalException(static_cast<char*>(roots[0]),
                                       static_cast<char*>(roots[1]),
                                       static_cast<char*>(roots[0]));
  } else {
    // Primitive non-string (number, boolean, null, undefined)
    char* skmessage = SafeStringifyToSK(env, exception);
    std::string msgStr(skmessage, SKIP_String_byteSize(skmessage));
    GcRootFrame<2> roots;
    roots[0] = sk_string_create("", 0);
    roots[1] = sk_string_create(msgStr.c_str(), msgStr.size());
    SkipRuntime_throwExternalException(static_cast<char*>(roots[0]),
                                       static_cast<char*>(roots[1]),
                                       static_cast<char*>(roots[0]));
  }
}

/*
  Call a JS function from C++ and forward JS exceptions to the Skip runtime.
  On success, delegates result handling to the `success` lambda.
  On failure, runs `failure` for cleanup before propagating the error.
*/
void* SKTryCatch(Napi::Env env, Napi::Function fn, Napi::Value recv,
                 const std::vector<napi_value>& args,
                 std::function<void*(Napi::Env, Napi::Value)> success,
                 std::function<void(Napi::Env)> failure) {
  try {
    Napi::Value result = fn.Call(recv, args);
    return success(env, result);
  } catch (const Napi::Error& e) {
    failure(env);
    HandleJSException(env, e.Value());
    return nullptr;
  }
}

// Same as SKTryCatch but for JS functions whose return value is unused.
void SKTryCatchVoid(Napi::Env env, Napi::Function fn, Napi::Value recv,
                    const std::vector<napi_value>& args,
                    std::function<void(Napi::Env)> success,
                    std::function<void(Napi::Env)> failure) {
  try {
    fn.Call(recv, args);
    success(env);
  } catch (const Napi::Error& e) {
    failure(env);
    HandleJSException(env, e.Value());
  }
}

/*
  Check that a binding property exists and is a function.
  On failure, throws a JS-visible error and returns false.
*/
bool JSCheckFunction(Napi::Object binding, const char* name) {
  Napi::Env env = binding.Env();
  Napi::Value value = binding.Get(name);
  if (value.IsUndefined()) {
    std::ostringstream error;
    error << "Missing function: " << name;
    Napi::Error::New(env, error.str()).ThrowAsJavaScriptException();
    return false;
  }
  if (!value.IsFunction()) {
    std::ostringstream error;
    error << name << " is not a function";
    Napi::Error::New(env, error.str()).ThrowAsJavaScriptException();
    return false;
  }
  return true;
}

/*
  Retrieve a function from the binding object.
  On failure, throws a Skip runtime exception instead of a JS one,
  so the error integrates with Skip's internal mechanism.
*/
Napi::Function CheckFunction(Napi::Object binding, const char* name) {
  Napi::Value value = binding.Get(name);
  if (value.IsUndefined()) {
    std::ostringstream error;
    error << "Undefined function: " << name;
    std::string msg = error.str();
    char* skempty = sk_string_create("", 0);
    char* skmessage = sk_string_create(msg.c_str(), msg.size());
    SkipRuntime_throwExternalException(skempty, skmessage, skempty);
  }
  if (!value.IsFunction()) {
    std::ostringstream error;
    error << "Invalid function: " << name;
    std::string msg = error.str();
    char* skempty = sk_string_create("", 0);
    char* skmessage = sk_string_create(msg.c_str(), msg.size());
    SkipRuntime_throwExternalException(skempty, skmessage, skempty);
  }
  return value.As<Napi::Function>();
}

/*
  Typed wrappers around SKTryCatch for common JS return types.
  The `env` parameter is currently unused (Napi::Env is derived from `binding`)
  but kept in the signature to preserve the existing API contract.
*/
void CallJSVoidFunction(Napi::Env /*env*/, Napi::Object binding,
                        const char* name, const std::vector<napi_value>& args) {
  Napi::Function function = CheckFunction(binding, name);
  SKTryCatchVoid(
      binding.Env(), function, binding, args, [](Napi::Env) {},
      [](Napi::Env) {});
}

void* CallJSFunction(Napi::Env /*env*/, Napi::Object binding, const char* name,
                     const std::vector<napi_value>& args) {
  Napi::Function function = CheckFunction(binding, name);
  return SKTryCatch(
      binding.Env(), function, binding, args,
      [](Napi::Env, Napi::Value result) -> void* {
        if (!result.IsExternal()) {
          const char* message = "Invalid function return type";
          char* skempty = sk_string_create("", 0);
          char* skmessage = sk_string_create(message, strlen(message));
          SkipRuntime_throwExternalException(skempty, skmessage, skempty);
        }
        return result.As<Napi::External<void>>().Data();
      },
      [](Napi::Env) {});
}

void* CallJSNullableFunction(Napi::Env /*env*/, Napi::Object binding,
                             const char* name,
                             const std::vector<napi_value>& args) {
  Napi::Function function = CheckFunction(binding, name);
  return SKTryCatch(
      binding.Env(), function, binding, args,
      [](Napi::Env, Napi::Value result) -> void* {
        if (!result.IsExternal() && !result.IsNull()) {
          const char* message = "Invalid function return type";
          char* skempty = sk_string_create("", 0);
          char* skmessage = sk_string_create(message, strlen(message));
          SkipRuntime_throwExternalException(skempty, skmessage, skempty);
        }
        if (result.IsExternal()) {
          return result.As<Napi::External<void>>().Data();
        }
        return (void*)nullptr;
      },
      [](Napi::Env) {});
}

double CallJSNumberFunction(Napi::Env /*env*/, Napi::Object binding,
                            const char* name,
                            const std::vector<napi_value>& args) {
  Napi::Function function = CheckFunction(binding, name);
  double returnValue = 0.0;
  SKTryCatch(
      binding.Env(), function, binding, args,
      [&returnValue](Napi::Env, Napi::Value result) -> void* {
        if (!result.IsNumber()) {
          const char* message = "Invalid function return type";
          char* skempty = sk_string_create("", 0);
          char* skmessage = sk_string_create(message, strlen(message));
          SkipRuntime_throwExternalException(skempty, skmessage, skempty);
        }
        returnValue = result.As<Napi::Number>().DoubleValue();
        return nullptr;
      },
      [](Napi::Env) {});
  return returnValue;
}

char* CallJSStringFunction(Napi::Env /*env*/, Napi::Object binding,
                           const char* name,
                           const std::vector<napi_value>& args) {
  Napi::Function function = CheckFunction(binding, name);
  return (char*)SKTryCatch(
      binding.Env(), function, binding, args,
      [](Napi::Env, Napi::Value result) -> void* {
        if (!result.IsString()) {
          const char* message = "Invalid function return type";
          char* skempty = sk_string_create("", 0);
          char* skmessage = sk_string_create(message, strlen(message));
          SkipRuntime_throwExternalException(skempty, skmessage, skempty);
        }
        std::string cppStr = result.As<Napi::String>().Utf8Value();
        return sk_string_create(cppStr.c_str(), cppStr.size());
      },
      [](Napi::Env) {});
}

char* CallJSNullableStringFunction(Napi::Env /*env*/, Napi::Object binding,
                                   const char* name,
                                   const std::vector<napi_value>& args) {
  Napi::Function function = CheckFunction(binding, name);
  return (char*)SKTryCatch(
      binding.Env(), function, binding, args,
      [](Napi::Env, Napi::Value result) -> void* {
        if (!result.IsString() && !result.IsNull()) {
          const char* message = "Invalid function return type";
          char* skempty = sk_string_create("", 0);
          char* skmessage = sk_string_create(message, strlen(message));
          SkipRuntime_throwExternalException(skempty, skmessage, skempty);
        }
        if (result.IsNull()) {
          return (void*)nullptr;
        }
        std::string cppStr = result.As<Napi::String>().Utf8Value();
        return (void*)sk_string_create(cppStr.c_str(), cppStr.size());
      },
      [](Napi::Env) {});
}

/*
  Catches Skip and std::exception errors raised by C++ code
  invoked from JS, and re-throws them as JS-visible errors.
  With NAPI_CPP_EXCEPTIONS enabled, Napi::Error propagates automatically
  and does not need to be handled here.
*/
void NatTryCatch(Napi::Env env, std::function<void(Napi::Env)> run) {
  try {
    run(env);
  } catch (skbinding::SkipException& e) {
    std::ostringstream error;
    error << e.name() << ": " << e.what();
    Napi::Error napiError = Napi::Error::New(env, error.str());
    char* stack = SkipRuntime_getExceptionStack(e.m_skipException);
    if (stack != nullptr && strlen(stack) > 0) {
      sk_string_check_c_safe(stack);
      napiError.Value().Set("stack", Napi::String::New(env, stack));
    }
    napiError.ThrowAsJavaScriptException();
  } catch (const Napi::Error&) {
    throw;
  } catch (std::exception& e) {
    Napi::Error::New(env, e.what()).ThrowAsJavaScriptException();
  }
}

/*
  Functions exposed directly to JS via main.cc bindings.
  They follow the node-addon-api callback signature:
  Napi::Value(const Napi::CallbackInfo&).
*/
Napi::Value RunWithGC(const Napi::CallbackInfo& info) {
  Napi::Env env = info.Env();
  if (info.Length() != 1) {
    throw Napi::TypeError::New(env, "Must have one parameter.");
  }
  if (!info[0].IsFunction()) {
    throw Napi::TypeError::New(env, "The parameter must be a function.");
  }
  SKObstack obstack = SKIP_new_Obstack();
  Napi::Function fn = info[0].As<Napi::Function>();
  try {
    Napi::Value result = fn.Call(env.Null(), {});
    SKIP_destroy_Obstack(obstack);
    return result;
  } catch (...) {
    SKIP_destroy_Obstack(obstack);
    throw;
  }
}

Napi::Value GetErrorObject(const Napi::CallbackInfo& info) {
  Napi::Env env = info.Env();
  if (info.Length() != 1) {
    throw Napi::TypeError::New(env, "Must have one parameter.");
  }
  if (!info[0].IsExternal()) {
    throw Napi::TypeError::New(env, "The parameter must be a pointer.");
  }
  GcRootFrame<1> roots;
  roots[0] = info[0].As<Napi::External<void>>().Data();

  std::ostringstream error;
  std::string stackStr;
  try {
    char* type = SkipRuntime_getExceptionType(roots[0]);
    if (type != nullptr) {
      size_t typeLen = SKIP_String_byteSize(type);
      if (typeLen > 0) {
        error.write(type, typeLen);
        error << ": ";
      }
    }
    char* msg = SkipRuntime_getExceptionMessage(roots[0]);
    if (msg != nullptr) {
      error.write(msg, SKIP_String_byteSize(msg));
    }
    char* stack = SkipRuntime_getExceptionStack(roots[0]);
    if (stack != nullptr) {
      size_t stackLen = SKIP_String_byteSize(stack);
      if (stackLen > 0) {
        stackStr.assign(stack, stackLen);
      }
    }
  } catch (...) {
    if (error.str().empty()) {
      error << "SkipException";
    }
  }
  Napi::Error napiError = Napi::Error::New(env, error.str());
  if (!stackStr.empty()) {
    napiError.Value().Set("stack", Napi::String::New(env, stackStr));
  }
  return napiError.Value();
}

SkipException::SkipException(void* exc)
    : m_skipException(exc), m_what("SkipException"), m_name("SkipException") {
  if (exc == nullptr) {
    return;
  }
  try {
    char* msg = SkipRuntime_getExceptionMessage(exc);
    if (msg != nullptr) {
      m_what.assign(msg, SKIP_String_byteSize(msg));
    }
  } catch (...) {
  }
  try {
    char* ty = (char*)SkipRuntime_getExceptionType(exc);
    if (ty != nullptr) {
      m_name.assign(ty, SKIP_String_byteSize(ty));
    }
  } catch (...) {
  }
}

const char* SkipException::what() const noexcept {
  return m_what.c_str();
}

const char* SkipException::name() const noexcept {
  return m_name.c_str();
}

}  // namespace skbinding
