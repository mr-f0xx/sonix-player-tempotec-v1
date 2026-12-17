// The 3.6.0 account module, part 1: bootstrap + sign-in + token harvest.
// See account.hpp for the design notes. Adapted from the wrapper-v2 daemon
// (aarch64) to armv7: the sret slot is the hidden first parameter, and the
// libc++ std::function ABI matches the libs' __ndk1 runtime.

#include "apple/account.hpp"

#include "apple/provision.hpp"
#include "apple/fps_cert.hpp"

#include <sys/mman.h>

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <thread>

#include <dlfcn.h>
#include <link.h>
#include <sys/stat.h>
#include <unistd.h>

#include "apple/abi.hpp"
#include "apple/guestelf.h"

namespace storeservicescore {
class ProtocolDialog;
class ProtocolDialogResponse;
}  // namespace storeservicescore
using ProtDialog = storeservicescore::ProtocolDialog;
using ProtResp = storeservicescore::ProtocolDialogResponse;

namespace wrapper::apple {

namespace {

// The fake "Apple Music Android client" tuple Apple's servers see. Order:
//   ClientIdentifier / VersionIdentifier / PlatformIdentifier /
//   ProductVersion   / DeviceModel       / BuildVersion       /
//   LocaleIdentifier / LanguageIdentifier / AndroidID
constexpr char kDefaultDeviceInfo[] =
    "Music/4.9/Android/10/Samsung S9/7663313/en-US/en-US/dc28071e981c439e";

constexpr int kDeviceInfoParts = 9;

std::vector<std::string> device_info_parts() {
    const char* env = std::getenv("AMP_DEVICE_INFO");
    std::string info = env && env[0] ? env : kDefaultDeviceInfo;
    std::vector<std::string> parts;
    size_t start = 0;
    while (parts.size() < (size_t)kDeviceInfoParts) {
        size_t slash = info.find('/', start);
        if (slash == std::string::npos) {
            parts.push_back(info.substr(start));
            break;
        }
        parts.push_back(info.substr(start, slash - start));
        start = slash + 1;
    }
    return parts;
}

std::string read_std_string(const abi::std_string* s) {
    if (!s) return {};
    if (s->_long.cap & 1u) {
        if (s->_long.data && s->_long.size) {
            return std::string(s->_long.data, s->_long.size);
        }
        return {};
    }
    return std::string(s->_short.str,
                       strnlen(s->_short.str, sizeof(s->_short.str)));
}

}  // namespace

const char* login_state_name(LoginState s) {
    switch (s) {
        case LoginState::LoggedOut: return "logged_out";
        case LoginState::InProgress: return "in_progress";
        case LoginState::Awaiting2FA: return "awaiting_2fa";
        case LoginState::Authenticated: return "authenticated";
        case LoginState::Failed: return "failed";
    }
    return "unknown";
}

// --- the bootstrap ----------------------------------------------------------

namespace {

// A stable storage block for the emplaced RequestContextConfig: the control
// block pointer goes in the first word, the object sits at +32. Process
// lifetime: Apple keeps shared/weak references past init.
alignas(16) std::uint8_t g_rcc_buf[2048];

// The 3.6.0 symbols, resolved once.
struct AuthSymbols {
    // bootstrap
    int (*resolv_set_nameservers_for_net)(unsigned, const char**, int, const char*);
    void (*FootHillConfig_config)(const abi::std_string*);
    void (*DeviceGUID_instance)(abi::shared_ptr*);  // sret shared_ptr
    void (*DeviceGUID_configure)(void* ret88, void* guid, const abi::std_string*,
                                 const abi::std_string*, const unsigned*, const std::uint8_t*);
    void (*make_shared_RequestContext)(abi::shared_ptr*, const abi::std_string*);
    std::uintptr_t vtable_RequestContextConfig;
    void (*RequestContextConfig_ctor)(void*);
    void (*RCC_setBaseDirectoryPath)(void*, const abi::std_string*);
    void (*RCC_setClientIdentifier)(void*, const abi::std_string*);
    void (*RCC_setVersionIdentifier)(void*, const abi::std_string*);
    void (*RCC_setPlatformIdentifier)(void*, const abi::std_string*);
    void (*RCC_setProductVersion)(void*, const abi::std_string*);
    void (*RCC_setDeviceModel)(void*, const abi::std_string*);
    void (*RCC_setBuildVersion)(void*, const abi::std_string*);
    void (*RCC_setLocaleIdentifier)(void*, const abi::std_string*);
    void (*RCC_setLanguageIdentifier)(void*, const abi::std_string*);
    void (*RequestContextManager_configure)(const abi::shared_ptr*);
    void (*RequestContext_init)(void* ret88, void* ctx, const abi::shared_ptr* rcc);
    void (*RequestContext_setFairPlayDirectoryPath)(void*, const abi::std_string*);
    void (*RequestContext_setPresentationInterface)(void*, const abi::shared_ptr*);
    void (*make_shared_AndroidPresentationInterface)(abi::shared_ptr*);
    void (*API_setCredentialsHandler)(void*, void*);
    void* (*set_dialog_handler)(void* this_, void* stdfunc_buf);
    void (*API_setDialogHandler)(void* this_, void* cb);
    void (*API_handleProtocolDialogResponse)(void*, const long long*,
                                             const abi::shared_ptr*);
    void* (*ProtocolDialog_title)(const void*);
    void* (*ProtocolDialog_buttons)(const void*);
    void* (*ProtocolButton_title)(const void*);
    void* (*ProtocolDialogResponse_ctor)(void*);
    void* (*ProtocolDialogResponse_setSelectedButton)(void*, const abi::shared_ptr*);
    std::uintptr_t vtable_CredentialsResponse;
    std::uintptr_t vtable_ProtocolDialogResponse;
    std::uintptr_t storeservicescore_base;
    void (*API_handleCredentialsResponse)(void*, const abi::shared_ptr*);
    void (*CredentialsResponse_ctor)(void*);
    void (*CredentialsResponse_setUserName)(void*, const abi::std_string*);
    void (*CredentialsResponse_setPassword)(void*, const abi::std_string*);
    void (*CredentialsResponse_setResponseType)(void*, int);
    int (*CR_requiresHSA2VerificationCode)(void*);
    void (*make_shared_AuthenticateFlow)(abi::shared_ptr*, const abi::shared_ptr*);
    void (*AuthenticateFlow_run)(void*);
    abi::shared_ptr* (*AuthenticateFlow_response)(void*);
    int (*AR_responseType)(void*);
    abi::shared_ptr* (*AR_error)(void*);
    abi::std_string* (*AR_customerMessage)(void*);
    int (*SEC_errorCode)(void*);
    const char* (*SEC_what)(void*);
    // std::string return => hidden sret pointer first, then this, then the
    // optional URLBag argument.
    void (*RequestContext_storeFrontIdentifier)(abi::std_string*, void*, const abi::shared_ptr*);
    // 3.6.0 FairPlay: getPersistentKey returns shared_ptr<string>, which
    // decryptContext turns into an SVFootHillPContext; kdContext exposes the
    // engine fp_sample_decrypt writes through.
    void* (*SVFootHillSessionCtrl_instance)();
    void (*SVFootHillSessionCtrl_getPersistentKey)(
        abi::shared_ptr*, void*, const abi::std_string*, const abi::std_string*,
        const abi::std_string*, const abi::std_string*, const abi::std_string*,
        const abi::std_string*, const abi::std_string*);
    void (*SVFootHillSessionCtrl_decryptContext)(abi::shared_ptr*, void*,
                                                 const abi::std_string*, const int*,
                                                 const std::uint8_t*);
    int (*SVFootHillSessionCtrl_error)(void*);
    void (*SVFootHillSessionCtrl_resetAllContexts)(void*);
    void** (*SVFootHillPContext_kdContext)(void*);
    long (*fp_sample_decrypt)(void*, std::uint32_t, void*, void*, std::size_t);
    // The playback lease (the store registers every playback: leaseStart /
    // leaseRenew / leaseStop from the URL bag). The message is per asset;
    // the session is built on our RequestContext. Opaque: buffers are
    // over-allocated and the library ctors/dtors run in place.
    void* (*PlaybackLeaseMessage_ctor)(void*, const long*);
    void (*PlaybackLeaseMessage_dtor)(void*);
    void (*PlaybackLeaseMessage_dtor2)(void*);
    void (*PlaybackLeaseMessage_setInterruptsOtherDevices)(void*, bool);
    void (*PlaybackLeaseMessage_setParam_str)(void*, const void*, const void*);
    void* (*PlaybackLeaseSession_ctor)(void*, const void*);
    void (*PlaybackLeaseSession_dtor)(void*);
    void (*PlaybackLeaseSession_beginLease)(void*, const void*, void*);
    void (*PlaybackLeaseSession_cancelAll)(void*);
    long (*PlaybackLeaseResponse_leaseDuration)(const void*);
    bool (*PlaybackLeaseResponse_didEndLease)(const void*);
    // token harvest HTTP
    void (*HTTPMessage_ctor_c1)(void*, std::string, std::string);
    void (*HTTPMessage_setHeader)(void*, const abi::std_string*, const abi::std_string*);
    void (*HTTPMessage_setBodyData)(void*, char*, unsigned int);
    const void* (*Data_bytes)(const void*);
    std::size_t (*Data_length)(const void*);
    void (*URLRequest_ctor)(void*, const abi::shared_ptr* msg, const abi::shared_ptr* ctx);
    void (*URLRequest_run)(void*);
    abi::shared_ptr* (*URLRequest_error)(void*);
    abi::shared_ptr* (*URLRequest_response)(void*);
    void (*URLRequest_setRequestParameter)(void*, const abi::std_string*, const abi::std_string*);
    abi::shared_ptr* (*URLResponse_underlyingResponse)(void*);
    // playback dispatch (PurchaseRequest + the CF plist walk)
    void (*PurchaseRequest_ctor)(void*, const abi::shared_ptr*);
    void (*PurchaseRequest_setProcessDialogActions)(void*, std::uint8_t);
    void (*PurchaseRequest_setURLBagKey)(void*, const abi::std_string*);
    void (*PurchaseRequest_setBuyParameters)(void*, const abi::std_string*);
    void (*PurchaseRequest_run)(void*);
    abi::shared_ptr* (*PurchaseRequest_response)(void*);
    abi::shared_ptr* (*PurchaseResponse_error)(void*);
    void (*PurchaseResponse_items)(abi::std_vector*, void*);  // sret (by-value vector)
    void* (*PurchaseItem_dictionary)(void*);
    void* (*URLResponse_protocolDictionary)(void*);
    void* (*CFRetain)(void*);
    void (*CFRelease)(void*);
    unsigned long (*CFGetTypeID)(const void*);
    unsigned long (*CFDictionaryGetTypeID)(void);
    long (*CFDictionaryGetCount)(const void*);
    void (*CFDictionaryGetKeysAndValues)(const void*, const void**, const void**);
    unsigned long (*CFArrayGetTypeID)(void);
    long (*CFArrayGetCount)(const void*);
    const void* (*CFArrayGetValueAtIndex)(const void*, long);
    unsigned long (*CFStringGetTypeID)(void);
    const char* (*CFStringGetCStringPtr)(const void*, unsigned long);
    int (*CFStringGetCString)(const void*, char*, long, unsigned long);
    long (*CFStringGetLength)(const void*);
    long (*CFStringGetMaximumSizeForEncoding)(long, unsigned long);
    unsigned long (*CFNumberGetTypeID)(void);
    int (*CFNumberIsFloatType)(const void*);
    int (*CFNumberGetValue)(const void*, long, void*);
    unsigned long (*CFBooleanGetTypeID)(void);
    int (*CFBooleanGetValue)(const void*);
    unsigned long (*CFDataGetTypeID)(void);
    const unsigned char* (*CFDataGetBytePtr)(const void*);
    long (*CFDataGetLength)(const void*);
    unsigned long (*CFDateGetTypeID)(void);
    double (*CFDateGetAbsoluteTime)(const void*);
    unsigned long (*CFNullGetTypeID)(void);
    std::string base_dir;
};

AuthSymbols g_auth{};

}  // namespace

bool AuthRuntime::initialize(Loader& loader, const std::string& libs_dir) {
    if (initialized_) {
        return true;
    }
    if (!loader.auth_ready()) {
        // The auth generation loads on demand here.
        if (!loader.open_auth(libs_dir)) {
            std::fprintf(stderr, "authrt: %s\n", loader.auth_last_error().c_str());
            return false;
        }
    }

    const char *self_load = std::getenv("AMP_GUEST_LOADER");
    const char *dyn_load = std::getenv("AMP_DYN_LINKER");
    const bool dynamic = dyn_load && dyn_load[0] == '1' &&
                         (!self_load || self_load[0] != '1');
    // The 3.6.0 surface spans three libraries; probe them in turn. The
    // dynamic path resolves through the Android linker's handles instead of
    // the guest loader's per-library tables.
    void* hs = loader.storeservicescore_handle();
    void* ha = loader.androidappmusic_handle();
    void* hm = loader.mediaplatform_handle();
    void* hcf = loader.corefoundation_handle();
    auto resolve = [&](void** slot, const char* mangled) {
        *slot = nullptr;
        if (dynamic) {
            for (void* h : {hs, ha, hm, hcf}) {
                if (h) {
                    *slot = dlsym(h, mangled);
                    if (*slot) return;
                }
            }
        } else {
            const std::string auth_dir = libs_dir + "/lib36";
            const char* auth_libs[] = {"libstoreservicescore.so", "libandroidappmusic.so",
                                       "libmediaplatform.so", "libCoreFoundation.so",
                                       nullptr};
            for (int i = 0; auth_libs[i]; i++) {
                *slot = guest_dlsym_in((auth_dir + "/" + auth_libs[i]).c_str(), mangled);
                if (*slot) return;
            }
        }
        std::fprintf(stderr, "authrt: unresolved %s\n", mangled);
    };

#define AMP_AUTHSYM(field) resolve((void**)&g_auth.field, abi::mangled::auth36::field)
    // The DNS hook ships inside the 3.6.0 closure (libcurl); the three-lib
    // chain above does not carry it.
    g_auth.resolv_set_nameservers_for_net =
        (decltype(g_auth.resolv_set_nameservers_for_net))guest_dlsym(
            abi::mangled::auth36::resolv_set_nameservers_for_net);
    AMP_AUTHSYM(FootHillConfig_config);
    AMP_AUTHSYM(DeviceGUID_instance);
    AMP_AUTHSYM(DeviceGUID_configure);
    AMP_AUTHSYM(PlaybackLeaseMessage_ctor);
    AMP_AUTHSYM(PlaybackLeaseMessage_dtor);
    AMP_AUTHSYM(PlaybackLeaseMessage_dtor2);
    AMP_AUTHSYM(PlaybackLeaseMessage_setInterruptsOtherDevices);
    AMP_AUTHSYM(PlaybackLeaseMessage_setParam_str);
    AMP_AUTHSYM(PlaybackLeaseSession_ctor);
    AMP_AUTHSYM(PlaybackLeaseSession_dtor);
    AMP_AUTHSYM(PlaybackLeaseSession_beginLease);
    AMP_AUTHSYM(PlaybackLeaseSession_cancelAll);
    AMP_AUTHSYM(PlaybackLeaseResponse_leaseDuration);
    AMP_AUTHSYM(PlaybackLeaseResponse_didEndLease);
    // D1 and D2 are the same code in this library set; some builds export
    // only the base-object form.
    if (!g_auth.PlaybackLeaseMessage_dtor && g_auth.PlaybackLeaseMessage_dtor2) {
        g_auth.PlaybackLeaseMessage_dtor = g_auth.PlaybackLeaseMessage_dtor2;
    }
    AMP_AUTHSYM(SVFootHillSessionCtrl_instance);
    AMP_AUTHSYM(SVFootHillSessionCtrl_getPersistentKey);
    AMP_AUTHSYM(SVFootHillSessionCtrl_decryptContext);
    AMP_AUTHSYM(SVFootHillSessionCtrl_error);
    AMP_AUTHSYM(SVFootHillSessionCtrl_resetAllContexts);
    AMP_AUTHSYM(SVFootHillPContext_kdContext);
    AMP_AUTHSYM(fp_sample_decrypt);
    AMP_AUTHSYM(PlaybackLeaseMessage_ctor);
    AMP_AUTHSYM(PlaybackLeaseMessage_dtor);
    AMP_AUTHSYM(PlaybackLeaseMessage_dtor2);
    AMP_AUTHSYM(PlaybackLeaseMessage_setInterruptsOtherDevices);
    AMP_AUTHSYM(PlaybackLeaseMessage_setParam_str);
    AMP_AUTHSYM(PlaybackLeaseSession_ctor);
    AMP_AUTHSYM(PlaybackLeaseSession_dtor);
    AMP_AUTHSYM(PlaybackLeaseSession_beginLease);
    AMP_AUTHSYM(PlaybackLeaseSession_cancelAll);
    AMP_AUTHSYM(PlaybackLeaseResponse_leaseDuration);
    AMP_AUTHSYM(PlaybackLeaseResponse_didEndLease);
    AMP_AUTHSYM(make_shared_RequestContext);
    resolve((void**)&g_auth.vtable_RequestContextConfig, abi::mangled::auth36::vtable_RequestContextConfig);
    AMP_AUTHSYM(RequestContextConfig_ctor);
    AMP_AUTHSYM(RCC_setBaseDirectoryPath);
    AMP_AUTHSYM(RCC_setClientIdentifier);
    AMP_AUTHSYM(RCC_setVersionIdentifier);
    AMP_AUTHSYM(RCC_setPlatformIdentifier);
    AMP_AUTHSYM(RCC_setProductVersion);
    AMP_AUTHSYM(RCC_setDeviceModel);
    AMP_AUTHSYM(RCC_setBuildVersion);
    AMP_AUTHSYM(RCC_setLocaleIdentifier);
    AMP_AUTHSYM(RCC_setLanguageIdentifier);
    AMP_AUTHSYM(RequestContextManager_configure);
    AMP_AUTHSYM(RequestContext_init);
    AMP_AUTHSYM(RequestContext_setFairPlayDirectoryPath);
    AMP_AUTHSYM(RequestContext_setPresentationInterface);
    AMP_AUTHSYM(make_shared_AndroidPresentationInterface);
    AMP_AUTHSYM(API_setCredentialsHandler);
    AMP_AUTHSYM(API_handleCredentialsResponse);
    resolve((void**)&g_auth.vtable_CredentialsResponse, abi::mangled::auth36::vtable_CredentialsResponse);
    AMP_AUTHSYM(CredentialsResponse_ctor);
    AMP_AUTHSYM(CredentialsResponse_setUserName);
    AMP_AUTHSYM(CredentialsResponse_setPassword);
    AMP_AUTHSYM(CredentialsResponse_setResponseType);
    AMP_AUTHSYM(CR_requiresHSA2VerificationCode);
    AMP_AUTHSYM(make_shared_AuthenticateFlow);
    AMP_AUTHSYM(AuthenticateFlow_run);
    AMP_AUTHSYM(AuthenticateFlow_response);
    AMP_AUTHSYM(AR_responseType);
    AMP_AUTHSYM(AR_error);
    AMP_AUTHSYM(AR_customerMessage);
    AMP_AUTHSYM(SEC_errorCode);
    AMP_AUTHSYM(SEC_what);
    AMP_AUTHSYM(RequestContext_storeFrontIdentifier);
    AMP_AUTHSYM(HTTPMessage_ctor_c1);
    AMP_AUTHSYM(HTTPMessage_setHeader);
    AMP_AUTHSYM(HTTPMessage_setBodyData);
    resolve((void**)&g_auth.Data_bytes, abi::mangled::Data_bytes);
    resolve((void**)&g_auth.Data_length, abi::mangled::Data_length);
    AMP_AUTHSYM(URLRequest_ctor);
    AMP_AUTHSYM(URLRequest_run);
    AMP_AUTHSYM(URLRequest_error);
    AMP_AUTHSYM(URLRequest_response);
    AMP_AUTHSYM(URLRequest_setRequestParameter);
    AMP_AUTHSYM(URLResponse_underlyingResponse);
    AMP_AUTHSYM(PurchaseRequest_ctor);
    AMP_AUTHSYM(PurchaseRequest_setProcessDialogActions);
    AMP_AUTHSYM(PurchaseRequest_setURLBagKey);
    AMP_AUTHSYM(PurchaseRequest_setBuyParameters);
    AMP_AUTHSYM(PurchaseRequest_run);
    AMP_AUTHSYM(PurchaseRequest_response);
    AMP_AUTHSYM(PurchaseResponse_error);
    AMP_AUTHSYM(PurchaseResponse_items);
    AMP_AUTHSYM(PurchaseItem_dictionary);
    AMP_AUTHSYM(URLResponse_protocolDictionary);
    AMP_AUTHSYM(CFRetain);
    AMP_AUTHSYM(CFRelease);
    AMP_AUTHSYM(CFGetTypeID);
    resolve((void**)&g_auth.CFDictionaryGetTypeID, abi::mangled::auth36::CFDictionaryGetTypeID_fn);
    AMP_AUTHSYM(CFDictionaryGetCount);
    AMP_AUTHSYM(CFDictionaryGetKeysAndValues);
    AMP_AUTHSYM(CFArrayGetTypeID);
    AMP_AUTHSYM(CFArrayGetCount);
    AMP_AUTHSYM(CFArrayGetValueAtIndex);
    AMP_AUTHSYM(CFStringGetTypeID);
    AMP_AUTHSYM(CFStringGetCStringPtr);
    AMP_AUTHSYM(CFStringGetCString);
    AMP_AUTHSYM(CFStringGetLength);
    AMP_AUTHSYM(CFStringGetMaximumSizeForEncoding);
    AMP_AUTHSYM(CFNumberGetTypeID);
    AMP_AUTHSYM(CFNumberIsFloatType);
    AMP_AUTHSYM(CFNumberGetValue);
    AMP_AUTHSYM(CFBooleanGetTypeID);
    AMP_AUTHSYM(CFBooleanGetValue);
    AMP_AUTHSYM(CFDataGetTypeID);
    AMP_AUTHSYM(CFDataGetBytePtr);
    AMP_AUTHSYM(CFDataGetLength);
    AMP_AUTHSYM(CFDateGetTypeID);
    AMP_AUTHSYM(CFDateGetAbsoluteTime);
    AMP_AUTHSYM(CFNullGetTypeID);
#undef AMP_AUTHSYM

    resolve((void**)&g_auth.API_setDialogHandler, abi::mangled::auth36::API_setDialogHandler);
    resolve((void**)&g_auth.API_handleProtocolDialogResponse,
            abi::mangled::auth36::API_handleProtocolDialogResponse);
    resolve((void**)&g_auth.set_dialog_handler, abi::mangled::auth36::Generic_setDialogHandler);
    resolve((void**)&g_auth.ProtocolDialog_title, abi::mangled::auth36::ProtocolDialog_title);
    resolve((void**)&g_auth.ProtocolDialog_buttons, abi::mangled::auth36::ProtocolDialog_buttons);
    resolve((void**)&g_auth.ProtocolButton_title, abi::mangled::auth36::ProtocolButton_title);
    resolve((void**)&g_auth.ProtocolDialogResponse_ctor,
            abi::mangled::auth36::ProtocolDialogResponse_ctor);
    resolve((void**)&g_auth.ProtocolDialogResponse_setSelectedButton,
            abi::mangled::auth36::ProtocolDialogResponse_setSelectedButton);

    // Pin the emplace vtables: not exported (weak, stripped). dladdr on the
    // resolved CredentialsResponse ctor gives the load base; the ctor's file
    // vaddr is 0xd704c (ARM/Thumb, so the dlsym value carries bit 0 set).
    if (g_auth.ProtocolDialogResponse_ctor) {
        Dl_info info{};
        if (dladdr(reinterpret_cast<const void*>(g_auth.ProtocolDialogResponse_ctor), &info) &&
            info.dli_fbase) {
            auto base = reinterpret_cast<std::uintptr_t>(info.dli_fbase);
            g_auth.storeservicescore_base = base;
            g_auth.vtable_CredentialsResponse =
                base + abi::mangled::auth36::vtable_CredentialsResponse_addr;
            g_auth.vtable_ProtocolDialogResponse =
                base + abi::mangled::auth36::vtable_ProtocolDialogResponse_addr;
            std::fprintf(stderr, "authrt: storeservicescore base=%p vtables pinned\n",
                         info.dli_fbase);
        }
    }

    // The lib's own debug-log gate, patched in place to always true: the
    // flow's failures are logged behind it, and the same-library calls
    // never see a preload's symbols. The gate is tiny -- r0=1, return --
    // so an eight-byte patch covers both the ARM and the Thumb shape.
    {
        void* gate = dlsym(RTLD_DEFAULT,
                           "_ZN13mediaplatform26DebugLogEnabledForPriorityENS_11LogPriorityE");
        if (gate) {
            uintptr_t addr = (uintptr_t)gate;
            bool thumb = (addr & 1) != 0;
            addr &= ~(uintptr_t)1;
            uintptr_t page = addr & ~(uintptr_t)4095;
            if (mprotect((void*)page, 8192, PROT_READ | PROT_WRITE | PROT_EXEC) == 0) {
                if (thumb) {
                    *(std::uint16_t*)addr = 0x2001;        // mov r0, #1
                    *(std::uint16_t*)(addr + 2) = 0x4770;  // bx lr
                } else {
                    *(std::uint32_t*)addr = 0xE3A00001;        // mov r0, #1
                    *(std::uint32_t*)(addr + 4) = 0xE12FFF1E;  // bx lr
                }
                std::fprintf(stderr, "authrt: the debug log gate patched (%s)\n",
                             thumb ? "thumb" : "arm");
            } else {
                std::fprintf(stderr, "authrt: the gate page refused the write\n");
            }
        }
    }

    sym_ = &loader.auth_sym();
    base_dir_ = std::getenv("AMP_BASE_DIR") ? std::getenv("AMP_BASE_DIR")
                                            : "/data/data/com.apple.android.music/files";
    std::string mkdir_cmd = std::string("mkdir -p ") + base_dir_ + "/mpl_db";
    (void)!system(mkdir_cmd.c_str());
    // Apple's libs derive the data root from ANDROID_DATA; the guest maps
    // guest paths onto host paths, so point it at the writable base.
    setenv("ANDROID_DATA", base_dir_.c_str(), 1);
    setenv("ANDROID_ROOT", "/system", 1);

    // DNS: the 3.6.0 stack carries its own resolver hook; without it the
    // bundled libcurl cannot reach the endpoints (bionic's resolv.conf is
    // elsewhere in the static guest).
    static const char* nameservers[2] = {"8.8.8.8", "8.8.4.4"};
    if (g_auth.resolv_set_nameservers_for_net) {
        g_auth.resolv_set_nameservers_for_net(0, nameservers, 2, ".");
    }

    // The machine's ADI provisioning: without it the login's own anisette
    // calls fail, and the credentials callback loops on the refusal. The
    // walk is the URL bag and the two dispatch posts, on the guest's own
    // curl, against the identity the base dir keeps.
    {
        auto parts = device_info_parts();
        std::string android_id = parts.size() >= 9 ? parts[8] : std::string();
        std::string model = parts.size() >= 5 ? parts[4] : std::string("Samsung S9");
        std::string os_ver = parts.size() >= 4 ? parts[3] : std::string("10");
        std::string build = parts.size() >= 6 ? parts[5] : std::string("7663313");
        std::string client_info = "<" + model + "> <" +
                                  (parts.size() >= 3 ? parts[2] : std::string("Android")) + ";" +
                                  os_ver + ";" + build +
                                  "> <com.apple.AuthKit/1 (com.apple.akd/1.0)>";
        wrapper::apple::adi_ensure_provisioned(base_dir_, libs_dir, android_id, client_info);
    }

    if (!init_foothill()) {
        return false;
    }
    if (!init_request_context(libs_dir)) {
        return false;
    }
    if (!init_presentation()) {
        return false;
    }
    initialized_ = true;
    std::fprintf(stderr, "authrt: 3.6.0 runtime ready (ctx=%p)\n", request_ctx_.obj);
    return true;
}

bool AuthRuntime::init_foothill(void) {
    auto parts = device_info_parts();
    if (parts.size() < (size_t)kDeviceInfoParts) {
        std::fprintf(stderr, "authrt: device info needs 9 slash-separated parts\n");
        return false;
    }
    auto android_id = abi::make_string_view(parts[8].c_str());
    if (g_auth.FootHillConfig_config) {
        g_auth.FootHillConfig_config(&android_id);
    }
    if (g_auth.DeviceGUID_instance) {
        // DeviceGUID::instance() -> shared_ptr<DeviceGUID> (sret in r0).
        g_auth.DeviceGUID_instance(&device_guid_);
        if (!device_guid_.obj) {
            std::fprintf(stderr, "authrt: DeviceGUID::instance returned null\n");
            return false;
        }
        alignas(16) static std::uint8_t cfg_ret[88];
        static const unsigned cfg_kind = 29;
        static const std::uint8_t cfg_flag = 1;
        auto empty = abi::make_string_view("");
        g_auth.DeviceGUID_configure(cfg_ret, device_guid_.obj, &android_id, &empty, &cfg_kind,
                                    &cfg_flag);
    }
    return true;
}

bool AuthRuntime::init_request_context(const std::string& /*libs_dir*/) {
    auto parts = device_info_parts();
    std::string mpl_db = base_dir_ + "/mpl_db";
    auto mpl_db_view = abi::make_string_view(mpl_db.c_str());
    g_auth.make_shared_RequestContext(&request_ctx_, &mpl_db_view);
    if (!request_ctx_.obj) {
        std::fprintf(stderr, "authrt: make_shared<RequestContext> returned null\n");
        return false;
    }

    // The config object: emplaced with a hand-rolled vtable pointer for the
    // shared_ptr control block (the wrapper original's init_ctx pattern).
    std::memset(g_rcc_buf, 0, sizeof(g_rcc_buf));
    *reinterpret_cast<void**>(g_rcc_buf) =
        reinterpret_cast<void*>(g_auth.vtable_RequestContextConfig + 2);
    abi::shared_ptr rcc;
    rcc.obj = g_rcc_buf + 32;
    rcc.ctrl_blk = g_rcc_buf;
    g_auth.RequestContextConfig_ctor(rcc.obj);

    g_auth.RCC_setBaseDirectoryPath(rcc.obj, &mpl_db_view);
    auto s0 = abi::make_string_view(parts[0].c_str());
    g_auth.RCC_setClientIdentifier(rcc.obj, &s0);
    auto s1 = abi::make_string_view(parts[1].c_str());
    g_auth.RCC_setVersionIdentifier(rcc.obj, &s1);
    auto s2 = abi::make_string_view(parts[2].c_str());
    g_auth.RCC_setPlatformIdentifier(rcc.obj, &s2);
    auto s3 = abi::make_string_view(parts[3].c_str());
    g_auth.RCC_setProductVersion(rcc.obj, &s3);
    auto s4 = abi::make_string_view(parts[4].c_str());
    g_auth.RCC_setDeviceModel(rcc.obj, &s4);
    auto s5 = abi::make_string_view(parts[5].c_str());
    g_auth.RCC_setBuildVersion(rcc.obj, &s5);
    auto s6 = abi::make_string_view(parts[6].c_str());
    g_auth.RCC_setLocaleIdentifier(rcc.obj, &s6);
    auto s7 = abi::make_string_view(parts[7].c_str());
    g_auth.RCC_setLanguageIdentifier(rcc.obj, &s7);

    g_auth.RequestContextManager_configure(&request_ctx_);

    alignas(16) static std::uint8_t rci_ret[88];
    g_auth.RequestContext_init(rci_ret, request_ctx_.obj, &rcc);

    auto fps_dir = abi::make_string_view(base_dir_.c_str());
    g_auth.RequestContext_setFairPlayDirectoryPath(request_ctx_.obj, &fps_dir);
    return true;
}

// Defined at the end of this file (C linkage, stable address).
extern "C" void amp_credentials_entry(const abi::shared_ptr* cred_request);
void dialog_autopick(long long dialog_id, const abi::shared_ptr* dialog,
                     const abi::shared_ptr* response_handler);
extern "C" void amp_dialog_entry(long long dialog_id,
                                 const abi::shared_ptr* dialog,
                                 const abi::shared_ptr* response_handler);

bool AuthRuntime::init_presentation(void) {
    g_auth.make_shared_AndroidPresentationInterface(&presentation_);
    if (!presentation_.obj) {
        std::fprintf(stderr, "authrt: make_shared<AndroidPresentationInterface> null\n");
        return false;
    }
    // The credentials handler: Apple's AuthenticateFlow calls back through
    // this when it wants username/password (and the 2FA code, appended to
    // the password per the Android flow's quirk).
    if (g_auth.API_setCredentialsHandler) {
        g_auth.API_setCredentialsHandler(presentation_.obj, (void*)&amp_credentials_entry);
    }
    if (g_auth.API_setDialogHandler) {
        g_auth.API_setDialogHandler(presentation_.obj, (void*)&amp_dialog_entry);
        std::fprintf(stderr, "authrt: dialog handler installed (C)\n");
    }
    // Wire the presentation interface into the RequestContext. Without this
    // AuthenticateFlow runs headless: it can never call back with the
    // credentials request or a protocol dialog, so login always ends in
    // response type 4 / state=failed. (wrapper-v2 runtime.cpp does this as
    // the last step of init_presentation_interface.)
    if (g_auth.RequestContext_setPresentationInterface && request_ctx_.obj) {
        g_auth.RequestContext_setPresentationInterface(request_ctx_.obj, &presentation_);
        std::fprintf(stderr, "authrt: presentation wired into RequestContext\n");
    }
    return true;
}

AuthRuntime& AuthRuntime::instance() {
    static AuthRuntime r;
    return r;
}

const abi::shared_ptr& AuthRuntime::request_ctx() const { return request_ctx_; }
const abi::shared_ptr& AuthRuntime::presentation() const { return presentation_; }
void* rt_presentation_obj(void) { return AuthRuntime::instance().presentation().obj; }

// --- the credentials bridge -------------------------------------------------


// Auto-pick "Use Existing Apple ID" on the "Sign In" dialog (the wrapper
// original's dialog handler, laid over the 3.6.0 ProtocolDialog surface).
// The id is long long: in the 3.6.0 armv7 mangling the callback takes
// `long long` (x), which occupies the r0-r1 aligned pair under AAPCS — a
// plain `long` here would make the first pointer arg read r1 (the id's
// high half) instead of r2.
void dialog_autopick(long long dialog_id, const abi::shared_ptr* dialog,
                     const abi::shared_ptr* response_handler) {
    if (!dialog || !dialog->obj || !g_auth.ProtocolDialog_title) {
        std::fprintf(stderr,
                     "auth: dialog entry id=%lld dialog=%p rh=%p title_fn=%p — bail\n",
                     dialog_id, (void*)dialog, (void*)(response_handler ? response_handler->obj : nullptr),
                     (void*)g_auth.ProtocolDialog_title);
        return;
    }
    abi::std_string* title_raw =
        reinterpret_cast<abi::std_string* (*)(const void*)>(g_auth.ProtocolDialog_title)(
            dialog->obj);
    std::string title = read_std_string(title_raw);

    // The response object: emplaced with the pinned ProtocolDialogResponse
    // vtable (object at +24 in the shared_ptr control block).
    auto* emplace = static_cast<std::uint8_t*>(::operator new(128));
    std::memset(emplace, 0, 128);
    *reinterpret_cast<void**>(emplace) =
        reinterpret_cast<void*>(g_auth.vtable_ProtocolDialogResponse + 2);
    abi::shared_ptr resp;
    resp.obj = emplace + 24;
    resp.ctrl_blk = emplace;
    g_auth.ProtocolDialogResponse_ctor(resp.obj);

    // The buttons live in an __ndk1::vector<shared_ptr<ProtocolButton>>;
    // buttons() returns a pointer to it directly (same convention as the
    // title() getter — verified live: the sret interpretation returned an
    // empty span, the pointer interpretation returns the real vector).
    auto buttons_fn =
        reinterpret_cast<abi::std_vector* (*)(const void*)>(
            reinterpret_cast<std::uintptr_t>(g_auth.ProtocolDialog_buttons));
    abi::std_vector* vec = buttons_fn(dialog->obj);
    auto* b = vec ? static_cast<abi::shared_ptr*>(vec->begin) : nullptr;
    auto* b_end = vec ? static_cast<abi::shared_ptr*>(vec->end) : nullptr;
    std::fprintf(stderr, "auth: buttons span [%p, %p)\n",
                 vec ? vec->begin : nullptr, vec ? vec->end : nullptr);
    bool picked = false;
    for (; b && b < b_end && !picked; ++b) {
        if (!b->obj) continue;
        abi::std_string* ts = reinterpret_cast<abi::std_string* (*)(const void*)>(
            g_auth.ProtocolButton_title)(b->obj);
        std::string label = read_std_string(ts);
        std::fprintf(stderr, "auth: button label: \"%s\"\n", label.c_str());
        if (label == "Use Existing Apple ID") {
            g_auth.ProtocolDialogResponse_setSelectedButton(resp.obj, b);
            picked = true;
        }
    }
    std::fprintf(stderr, "auth: dialog \"%s\" picked_existing=%s\n", title.c_str(),
                 picked ? "yes" : "no");

    // Fire Apple's response through the presentation interface's
    // handleProtocolDialogResponse — the proven wrapper-v2 path. The response
    // handler object Apple passed is deliberately not invoked directly: its
    // operator() vtable slot differs between the two library generations and
    // a wrong slot faults (observed SIGSEGV under the armv7 3.6.0 set).
    if (g_auth.API_handleProtocolDialogResponse) {
        long long id = dialog_id;
        g_auth.API_handleProtocolDialogResponse(rt_presentation_obj(), &id, &resp);
    }
}

void credentials_callback(const abi::shared_ptr* cred_request) {
    AuthRuntime& rt = AuthRuntime::instance();
    if (!rt.initialized() || !rt.presentation().obj) {
        return;
    }
    const bool need_2fa = (cred_request && cred_request->obj && g_auth.CR_requiresHSA2VerificationCode)
                              ? (g_auth.CR_requiresHSA2VerificationCode(cred_request->obj) != 0)
                              : false;
    std::fprintf(stderr, "auth: CredentialsRequest HSA2=%s\n", need_2fa ? "yes" : "no");

    std::string username, password;
    Account::instance().fetch_credentials_blocking(&username, &password, need_2fa);

    // The response: emplaced 80-byte block, control block pointer in the
    // first word, object at +24 (the wrapper original's layout).
    auto* emplace = static_cast<std::uint8_t*>(::operator new(80));
    std::memset(emplace + 8, 0, 16);
    *reinterpret_cast<void**>(emplace) =
        reinterpret_cast<void*>(g_auth.vtable_CredentialsResponse + 2);
    abi::shared_ptr cred_resp;
    cred_resp.obj = emplace + 24;
    cred_resp.ctrl_blk = emplace;

    g_auth.CredentialsResponse_ctor(cred_resp.obj);
    auto user_view = abi::make_string_view(username.c_str());
    g_auth.CredentialsResponse_setUserName(cred_resp.obj, &user_view);
    auto pass_view = abi::make_string_view(password.c_str());
    g_auth.CredentialsResponse_setPassword(cred_resp.obj, &pass_view);
    g_auth.CredentialsResponse_setResponseType(cred_resp.obj, 2 /* kSubmit */);

    g_auth.API_handleCredentialsResponse(rt.presentation().obj, &cred_resp);
}

// --- the account ------------------------------------------------------------

namespace {

std::mutex g_acct_mu;
std::condition_variable g_acct_cv;
std::condition_variable g_2fa_cv;
LoginState g_state = LoginState::LoggedOut;
std::string g_apple_id, g_password, g_2fa_code;
bool g_2fa_submitted = false;
bool g_aborted = false;
Tokens g_tokens;
std::string g_last_error;
int g_last_error_code = 0;
std::thread g_worker;

}  // namespace

Account& Account::instance() {
    static Account a;
    return a;
}

LoginState Account::state() const {
    std::lock_guard<std::mutex> g(g_acct_mu);
    return g_state;
}

AccountSnapshot Account::snapshot() const {
    std::lock_guard<std::mutex> g(g_acct_mu);
    AccountSnapshot snap;
    snap.state = g_state;
    snap.apple_id = g_apple_id;
    if (g_state == LoginState::Authenticated) {
        snap.storefront = g_tokens.storefront;
        snap.dsid = g_tokens.dsid;
        snap.dev_token = g_tokens.dev_token;
        snap.music_user_token = g_tokens.music_user_token;
    }
    if (g_state == LoginState::Failed) {
        snap.last_error = g_last_error;
        snap.last_error_code = g_last_error_code;
    }
    return snap;
}

bool Account::start_login(const std::string& apple_id, const std::string& password) {
    std::lock_guard<std::mutex> g(g_acct_mu);
    if (g_state == LoginState::InProgress || g_state == LoginState::Awaiting2FA) {
        return false;
    }
    if (g_worker.joinable()) {
        g_worker.join();
    }
    g_apple_id = apple_id;
    g_password = password;
    g_2fa_code.clear();
    g_2fa_submitted = false;
    g_aborted = false;
    g_tokens = Tokens{};
    g_last_error.clear();
    g_last_error_code = 0;
    g_state = LoginState::InProgress;
    g_acct_cv.notify_all();
    g_worker = std::thread(&Account::worker_main, this);
    return true;
}

bool Account::submit_2fa(const std::string& code) {
    std::lock_guard<std::mutex> g(g_acct_mu);
    if (g_state != LoginState::Awaiting2FA) {
        return false;
    }
    g_2fa_code = code;
    g_2fa_submitted = true;
    g_state = LoginState::InProgress;
    g_acct_cv.notify_all();
    g_2fa_cv.notify_all();
    return true;
}

void Account::logout() {
    {
        std::lock_guard<std::mutex> g(g_acct_mu);
        g_aborted = true;
        g_2fa_cv.notify_all();
        g_acct_cv.notify_all();
    }
    if (g_worker.joinable()) {
        g_worker.join();
    }
    std::lock_guard<std::mutex> g(g_acct_mu);
    g_state = LoginState::LoggedOut;
    g_apple_id.clear();
    g_password.clear();
    g_2fa_code.clear();
    g_2fa_submitted = false;
    g_aborted = false;
    g_tokens = Tokens{};
    g_acct_cv.notify_all();
}

void Account::fetch_credentials_blocking(std::string* username, std::string* password,
                                         bool needs_2fa) {
    std::unique_lock<std::mutex> g(g_acct_mu);
    if (!needs_2fa) {
        *username = g_apple_id;
        *password = g_password;
        return;
    }
    // Park as Awaiting2FA; submit_2fa()/logout() wake us.
    g_state = LoginState::Awaiting2FA;
    g_acct_cv.notify_all();
    std::fprintf(stderr, "auth: HSA2 challenge at %ld; waiting for the code (5 min)\n",
                 static_cast<long>(std::time(nullptr)));
    const auto timeout = std::chrono::minutes(30);
    g_2fa_cv.wait_for(g, timeout, [] { return g_2fa_submitted || g_aborted; });
    g_state = LoginState::InProgress;
    g_acct_cv.notify_all();
    *username = g_apple_id;
    if (g_aborted || !g_2fa_submitted) {
        std::fprintf(stderr, "auth: HSA2 timeout/abort; sending the plain password\n");
        *password = g_password;
        return;
    }
    std::fprintf(stderr, "auth: HSA2 code received (len=%zu); sending password+code at %ld\n",
                 g_2fa_code.size(), static_cast<long>(std::time(nullptr)));
    // Upstream quirk: the Android AuthenticateFlow expects the 2FA code
    // appended to the password field.
    *password = g_password + g_2fa_code;
}

void Account::finish_authenticated(Tokens t) {
    std::lock_guard<std::mutex> g(g_acct_mu);
    g_tokens = std::move(t);
    g_apple_id = g_tokens.apple_id;
    // Wipe the password now the flow is done.
    g_password.assign(g_password.size(), '\0');
    g_password.clear();
    g_2fa_code.assign(g_2fa_code.size(), '\0');
    g_2fa_code.clear();
    g_2fa_submitted = false;
    g_state = LoginState::Authenticated;
    g_acct_cv.notify_all();
}

void Account::finish_failed(std::string message, int code) {
    std::lock_guard<std::mutex> g(g_acct_mu);
    g_last_error = std::move(message);
    g_last_error_code = code;
    g_password.assign(g_password.size(), '\0');
    g_password.clear();
    g_2fa_code.assign(g_2fa_code.size(), '\0');
    g_2fa_code.clear();
    g_2fa_submitted = false;
    g_state = LoginState::Failed;
    g_acct_cv.notify_all();
}

// --- the token harvest ------------------------------------------------------

namespace {

// HTTPMessage: manual emplace layout; the storage must outlive the C++ stack
// frame (URLRequest/HTTPRequest can retain references past run()).
struct HTTPMessageHolder {
    static constexpr std::size_t kSize = 4096;
    std::uint8_t* buf = nullptr;
    abi::shared_ptr sp{};

    void init(void** vtable) {
        void* raw = nullptr;
        if (::posix_memalign(&raw, 16, kSize) != 0 || !raw) {
            std::fprintf(stderr, "auth: HTTPMessageHolder alloc failed\n");
            std::abort();
        }
        buf = static_cast<std::uint8_t*>(raw);
        std::memset(buf, 0, kSize);
        *reinterpret_cast<void**>(buf) = vtable + 2;
        sp.obj = buf + 32;
        sp.ctrl_blk = buf;
    }
};

std::string extract_json_field(const std::string& body, const char* field) {
    // The answers are tiny JSON ("token": "..."); a targeted scan avoids
    // pulling a parser into the guest.
    std::string key = std::string("\"") + field + "\"";
    size_t k = body.find(key);
    if (k == std::string::npos) return {};
    k = body.find(':', k + key.size());
    if (k == std::string::npos) return {};
    k++;
    while (k < body.size() && (body[k] == ' ' || body[k] == '\t')) k++;
    if (k >= body.size() || body[k] != '"') return {};
    k++;
    std::string out;
    while (k < body.size() && body[k] != '"') {
        if (body[k] == '\\' && k + 1 < body.size()) {
            k++;
        }
        out.push_back(body[k]);
        k++;
    }
    return out;
}

std::string base64url_decode(const std::string& in) {
    static const int8_t T[256] = {
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1, -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1, 52,53,54,55,56,57,58,59,60,61,-1,-1,-1, 0,-1,-1,
        -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14, 15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,63,
        -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40, 41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
    };
    std::string out;
    int bits = 0, val = 0;
    for (unsigned char c : in) {
        int v = T[c];
        if (v < 0) {
            if (c == '=' || c == '\r' || c == '\n') continue;
            return {};
        }
        val = (val << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<char>((val >> bits) & 0xff));
        }
    }
    return out;
}

std::string jwt_payload_field(const std::string& jwt, const char* field) {
    // header.payload.signature
    size_t p1 = jwt.find('.');
    if (p1 == std::string::npos) return {};
    size_t p2 = jwt.find('.', p1 + 1);
    if (p2 == std::string::npos) return {};
    std::string json = base64url_decode(jwt.substr(p1 + 1, p2 - p1 - 1));
    return extract_json_field(json, field);
}

struct UrlResult {
    std::string body;
    int error_code = 0;
    std::string error_what;
    bool ok = false;
};

UrlResult run_request(const abi::shared_ptr& req_ctx, HTTPMessageHolder& msg,
                      const std::vector<std::pair<std::string, std::string>>& params) {
    UrlResult r;
    constexpr std::size_t kUrlReqSize = 8192;
    void* url_req_raw = nullptr;
    if (::posix_memalign(&url_req_raw, 16, kUrlReqSize) != 0 || !url_req_raw) {
        std::fprintf(stderr, "auth: url request alloc failed\n");
        return r;
    }
    std::uint8_t* url_req = static_cast<std::uint8_t*>(url_req_raw);
    std::memset(url_req, 0, kUrlReqSize);
    g_auth.URLRequest_ctor(url_req, &msg.sp, &req_ctx);
    for (const auto& p : params) {
        auto n = abi::make_string_view(p.first.c_str());
        auto v = abi::make_string_view(p.second.c_str());
        g_auth.URLRequest_setRequestParameter(url_req, &n, &v);
    }
    g_auth.URLRequest_run(url_req);

    abi::shared_ptr* err = g_auth.URLRequest_error(url_req);
    if (err && err->obj) {
        r.error_code = g_auth.SEC_errorCode(err->obj);
        const char* what = g_auth.SEC_what(err->obj);
        if (what) r.error_what = what;
        std::fprintf(stderr, "auth: run_request error obj code=%d what=%s\n", r.error_code,
                     r.error_what.c_str());
        return r;
    }
    abi::shared_ptr* resp = g_auth.URLRequest_response(url_req);
    if (!resp || !resp->obj) {
        std::fprintf(stderr, "auth: run_request no response object\n");
        return r;
    }
    abi::shared_ptr* inner = g_auth.URLResponse_underlyingResponse(resp->obj);
    if (!inner || !inner->obj) {
        std::fprintf(stderr, "auth: run_request no underlying response\n");
        return r;
    }
    // The body is a mediaplatform::Data* member of the HTTPMessage; on
    // armv7 (32-bit) it sits at +24 -- bodyData() itself is literally
    // `Data::bytes(*(Data**)(this+24))` in this library set. The aarch64
    // wrapper's +48 is the same field in the 64-bit layout.
    std::uint8_t* obj = static_cast<std::uint8_t*>(inner->obj);
    void* data = nullptr;
    std::memcpy(&data, obj + 24, sizeof(data));
    std::size_t len = 0;
    const char* body = nullptr;
    const std::uintptr_t dv = reinterpret_cast<std::uintptr_t>(data);
    if (dv >= 0x10000000u && dv < 0x80000000u && (dv & 3u) == 0 && g_auth.Data_bytes &&
        g_auth.Data_length) {
        body = static_cast<const char*>(g_auth.Data_bytes(data));
        len = g_auth.Data_length(data);
    }
    if (body && len > 0 && len <= (1u << 20)) {
        r.body.assign(body, len);
        // Native Data may carry a trailing NUL; drop it, not real content.
        while (!r.body.empty() && r.body.back() == '\0') r.body.pop_back();
        r.ok = true;
    }
    return r;
}

std::string harvest_storefront(const abi::shared_ptr& req_ctx) {
    if (g_auth.RequestContext_storeFrontIdentifier) {
        // std::string is returned via sret; the context answers from its own
        // URL bag when the passed bag is null.
        abi::shared_ptr bag{};
        alignas(8) std::uint8_t buf[48] = {};
        g_auth.RequestContext_storeFrontIdentifier(
            reinterpret_cast<abi::std_string*>(buf), req_ctx.obj, &bag);
        std::string s = read_std_string(reinterpret_cast<abi::std_string*>(buf));
        if (!s.empty()) return s;
    }
    return "us";
}

bool harvest_tokens(const abi::shared_ptr& req_ctx, const std::string& guid, Tokens* out) {
    // The store endpoints identify the calling app by these headers; the
    // createMusicToken call rejects a request without them ("Application
    // bundleId or bundleVersion not received").
    auto set_header = [](void* msg, const char* key, const char* value) {
        auto k = abi::make_string_view(key);
        auto v = abi::make_string_view(value);
        g_auth.HTTPMessage_setHeader(msg, &k, &v);
    };

    // 1. the developer ("media API") token
    HTTPMessageHolder dev_msg;
    dev_msg.init(nullptr);
    g_auth.HTTPMessage_ctor_c1(dev_msg.sp.obj, std::string("https://sf-api-token-service.itunes.apple.com/apiToken"),
                               std::string("GET"));
    // The token service wants its client named: the lite wrapper passes
    // clientId=musicAndroid&version=1 and the bare call answers 429
    // "Missing clientId parameter".
    UrlResult dev = run_request(req_ctx, dev_msg,
                                {{"guid", guid}, {"clientId", "musicAndroid"}, {"version", "1"}});
    if (!dev.ok || dev.error_code) {
        std::fprintf(stderr, "auth: dev token failed code=%d what=%s\n", dev.error_code,
                     dev.error_what.c_str());
        return false;
    }
    out->dev_token = extract_json_field(dev.body, "token");
    if (out->dev_token.empty()) {
        std::fprintf(stderr, "auth: dev token missing in response (%.80s)\n", dev.body.c_str());
        return false;
    }

    // 2. the per-account music user token, asserted against the dev token.
    // This endpoint takes a JSON POST body (the wrapper-v2 shape); the
    // response names the token "music_token".
    const long long now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::system_clock::now().time_since_epoch())
                                 .count();
    std::string payload = "{\"guid\":\"" + guid + "\",\"assertion\":\"" +
                          out->dev_token + "\",\"tcc-acceptance-date\":\"" +
                          std::to_string(now_ms) + "\"}";
    HTTPMessageHolder mus_msg;
    mus_msg.init(nullptr);
    g_auth.HTTPMessage_ctor_c1(mus_msg.sp.obj,
                               std::string("https://play.itunes.apple.com/WebObjects/MZPlay.woa/wa/createMusicToken"),
                               std::string("POST"));
    set_header(mus_msg.sp.obj, "Content-Type", "application/json; charset=UTF-8");
    set_header(mus_msg.sp.obj, "Expect", "");
    set_header(mus_msg.sp.obj, "X-Apple-Requesting-Bundle-Id", "com.apple.android.music");
    set_header(mus_msg.sp.obj, "X-Apple-Requesting-Bundle-Version",
               "Music/4.9 Android/10 model/Samsung S9 build/7663313 (dt:66)");
    g_auth.HTTPMessage_setBodyData(mus_msg.sp.obj, payload.data(),
                                   static_cast<unsigned int>(payload.size()));
    UrlResult mus = run_request(req_ctx, mus_msg, {});
    if (!mus.ok || mus.error_code) {
        std::fprintf(stderr, "auth: music token failed code=%d what=%s\n", mus.error_code,
                     mus.error_what.c_str());
        return false;
    }
    out->music_user_token = extract_json_field(mus.body, "music_token");
    if (out->music_user_token.empty()) {
        out->music_user_token = extract_json_field(mus.body, "musicToken");
    }
    if (out->music_user_token.empty()) {
        std::fprintf(stderr, "auth: music token missing in response (%.160s)\n", mus.body.c_str());
        return false;
    }

    if (auto d = jwt_payload_field(out->dev_token, "dsid"); !d.empty()) {
        out->dsid = std::move(d);
    }
    out->storefront = harvest_storefront(req_ctx);
    return true;
}

// The cached-session marker Apple writes on the first successful auth.
bool warm_session_present(const std::string& base_dir) {
    std::string kvs = base_dir + "/mpl_db/kvs.sqlitedb";
    struct stat st;
    if (::stat(kvs.c_str(), &st) != 0) return false;
    return S_ISREG(st.st_mode) && st.st_size > 0;
}

// --- the playback dispatch --------------------------------------------------
// PurchaseRequest is the subscriber download dispatch: it returns, per adam
// id, an MZ-protocol property list whose per-song dictionaries carry the
// master HLS playlist URL (and every variant's assets). The player only
// needs songList[].hls-playlist-url, but the whole item dictionary is
// serialized so future callers (downloads, artwork) can walk it too.

constexpr unsigned long kCFStringEncodingUTF8 = 0x08000100;
constexpr long kCFNumberSInt64Type = 4;
constexpr long kCFNumberFloat64Type = 6;
constexpr double kCFAbsoluteTimeIntervalSince1970 = 978307200.0;
constexpr int kJsonMaxDepth = 32;

void json_escape_into(std::string* out, const char* s, size_t n) {
    out->push_back('"');
    for (size_t i = 0; i < n; i++) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        switch (c) {
        case '"': *out += "\\\""; break;
        case '\\': *out += "\\\\"; break;
        case '\b': *out += "\\b"; break;
        case '\f': *out += "\\f"; break;
        case '\n': *out += "\\n"; break;
        case '\r': *out += "\\r"; break;
        case '\t': *out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                *out += buf;
            } else {
                out->push_back(static_cast<char>(c));
            }
        }
    }
    out->push_back('"');
}

std::string cf_string_value(const void* str) {
    if (!str || !g_auth.CFStringGetCStringPtr) return {};
    const char* fast = g_auth.CFStringGetCStringPtr(str, kCFStringEncodingUTF8);
    if (fast) return std::string(fast);
    if (!g_auth.CFStringGetLength || !g_auth.CFStringGetCString) return {};
    long len = g_auth.CFStringGetLength(str);
    if (len <= 0) return {};
    long max = g_auth.CFStringGetMaximumSizeForEncoding(len, kCFStringEncodingUTF8) + 1;
    std::vector<char> buf(static_cast<size_t>(max), 0);
    if (!g_auth.CFStringGetCString(str, buf.data(), max, kCFStringEncodingUTF8)) return {};
    return std::string(buf.data());
}

void cf_to_json(const void* cf, std::string* out, int depth) {
    if (!cf || depth > kJsonMaxDepth || !g_auth.CFGetTypeID) {
        *out += "null";
        return;
    }
    const unsigned long tid = g_auth.CFGetTypeID(cf);
    if (tid == g_auth.CFDictionaryGetTypeID()) {
        *out += '{';
        long n = g_auth.CFDictionaryGetCount(cf);
        if (n > 0) {
            std::vector<const void*> keys(static_cast<size_t>(n));
            std::vector<const void*> vals(static_cast<size_t>(n));
            g_auth.CFDictionaryGetKeysAndValues(cf, keys.data(), vals.data());
            bool first = true;
            for (long i = 0; i < n; i++) {
                if (!keys[i] || g_auth.CFGetTypeID(keys[i]) != g_auth.CFStringGetTypeID()) {
                    continue;  // MZ plists only use string keys
                }
                std::string k = cf_string_value(keys[i]);
                if (k.empty()) continue;
                if (!first) *out += ',';
                first = false;
                json_escape_into(out, k.data(), k.size());
                *out += ':';
                cf_to_json(vals[i], out, depth + 1);
            }
        }
        *out += '}';
        return;
    }
    if (tid == g_auth.CFArrayGetTypeID()) {
        *out += '[';
        long n = g_auth.CFArrayGetCount(cf);
        for (long i = 0; i < n; i++) {
            if (i) *out += ',';
            cf_to_json(g_auth.CFArrayGetValueAtIndex(cf, i), out, depth + 1);
        }
        *out += ']';
        return;
    }
    if (tid == g_auth.CFStringGetTypeID()) {
        std::string v = cf_string_value(cf);
        json_escape_into(out, v.data(), v.size());
        return;
    }
    if (tid == g_auth.CFNumberGetTypeID()) {
        if (g_auth.CFNumberIsFloatType(cf)) {
            double v = 0;
            g_auth.CFNumberGetValue(cf, kCFNumberFloat64Type, &v);
            char buf[40];
            std::snprintf(buf, sizeof(buf), "%.17g", v);
            *out += buf;
        } else {
            std::int64_t v = 0;
            g_auth.CFNumberGetValue(cf, kCFNumberSInt64Type, &v);
            char buf[24];
            std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(v));
            *out += buf;
        }
        return;
    }
    if (tid == g_auth.CFBooleanGetTypeID()) {
        *out += g_auth.CFBooleanGetValue(cf) ? "true" : "false";
        return;
    }
    if (tid == g_auth.CFDataGetTypeID()) {
        // Base64 so the JSON stays string-friendly.
        const unsigned char* p = g_auth.CFDataGetBytePtr(cf);
        long n = g_auth.CFDataGetLength(cf);
        static const char tbl[] =
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        *out += '"';
        if (p && n > 0) {
            unsigned val = 0;
            int valb = -6;
            for (long i = 0; i < n; i++) {
                val = (val << 8) + p[i];
                valb += 8;
                while (valb >= 0) {
                    out->push_back(tbl[(val >> valb) & 0x3F]);
                    valb -= 6;
                }
            }
            if (valb > -6) out->push_back(tbl[((val << 8) >> (valb + 8)) & 0x3F]);
            while (out->size() % 4 != 0) out->push_back('=');
        }
        *out += '"';
        return;
    }
    if (tid == g_auth.CFDateGetTypeID()) {
        double unix_secs = g_auth.CFDateGetAbsoluteTime(cf) + kCFAbsoluteTimeIntervalSince1970;
        std::time_t t = static_cast<std::time_t>(unix_secs);
        std::tm tm_utc{};
        gmtime_r(&t, &tm_utc);
        char buf[32];
        std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm_utc);
        json_escape_into(out, buf, std::strlen(buf));
        return;
    }
    *out += "null";  // CFNull and anything unexpected
}

// PurchaseItem wraps a retained CFDictionaryRef at object offset 0; in the
// pinned APK dictionary() itself just returns `this`, so prefer the member.
void* purchase_item_cfdictionary(void* item_obj) {
    if (!item_obj) return nullptr;
    void* from_member = *static_cast<void**>(item_obj);
    if (g_auth.PurchaseItem_dictionary) {
        void* ret = g_auth.PurchaseItem_dictionary(item_obj);
        if (ret && ret != item_obj &&
            g_auth.CFGetTypeID(ret) == g_auth.CFDictionaryGetTypeID()) {
            return ret;
        }
    }
    return from_member;
}

}  // namespace

// The loader reference the deferred runtime init needs; set by
// auth_bootstrap before any opcode can arrive, read by the lazy paths.
static Loader* g_deferred_loader = nullptr;
static std::string g_deferred_libs_dir;

bool playback_dispatch(const std::string& adam_id, std::string* body, std::string* error) {
    AuthRuntime& rt = AuthRuntime::instance();
    if (!rt.initialized()) {
        // A re-spawned daemon (the idle killer, a reboot) takes OpPlayback as
        // its first opcode: the account lives in the cached session, so bring
        // the runtime up here the same way the FairPlay path does. Without
        // this, full-track playback failed until the next sign-in.
        if (!g_deferred_loader ||
            !rt.initialize(*g_deferred_loader, g_deferred_libs_dir) ||
            !rt.request_ctx().obj) {
            *error = "auth runtime not initialized";
            return false;
        }
    }
    if (!rt.request_ctx().obj) {
        *error = "auth runtime not initialized";
        return false;
    }
    if (adam_id.empty()) {
        *error = "adam_id required";
        return false;
    }
    for (char c : adam_id) {
        if (c < '0' || c > '9') {
            *error = "adam_id must be numeric";
            return false;
        }
    }
    const abi::shared_ptr req_ctx = rt.request_ctx();

    // PurchaseRequest is heavy; the upstream lifetime model keeps the storage
    // forever. One buffer, never freed. Plain static, not thread_local: the
    // IPC layer serializes auth-mode calls under one mutex, and a TLS
    // segment in the static bionic build trips qemu's alignment floor.
    alignas(16) static std::uint8_t pr_buf[8192];
    std::memset(pr_buf, 0, sizeof(pr_buf));

    g_auth.PurchaseRequest_ctor(pr_buf, &req_ctx);
    g_auth.PurchaseRequest_setProcessDialogActions(pr_buf, 1);
    auto bag = abi::make_string_view("subDownload");
    g_auth.PurchaseRequest_setURLBagKey(pr_buf, &bag);
    // The "S" productType + "SUBS" pricing asks the storefront for the
    // subscriber download dispatch (every variant), not the streaming-only
    // asset. adam_id was validated digits-only above.
    std::string buy = "salableAdamId=" + adam_id + "&price=0&pricingParameters=SUBS&productType=S";
    auto buy_view = abi::make_string_view(buy.c_str());
    g_auth.PurchaseRequest_setBuyParameters(pr_buf, &buy_view);

    g_auth.PurchaseRequest_run(pr_buf);

    // Pull the PurchaseResponse: surface Apple's StoreErrorCondition, then
    // walk items() -- run() does not fire the URLResponse preprocessor, so
    // the item dictionaries ARE the dispatch.
    abi::shared_ptr* resp = g_auth.PurchaseRequest_response(pr_buf);
    if (!resp || !resp->obj) {
        *error = "PurchaseRequest produced no response (HTTP failure before parsing)";
        return false;
    }
    abi::shared_ptr* err = g_auth.PurchaseResponse_error(resp->obj);
    if (err && err->obj) {
        int code = g_auth.SEC_errorCode(err->obj);
        const char* what = g_auth.SEC_what(err->obj);
        *error = "Apple store error code=" + std::to_string(code);
        if (what && *what) *error += std::string(": ") + what;
        return false;
    }

    abi::std_vector items{};
    g_auth.PurchaseResponse_items(&items, resp->obj);
    const auto* begin = static_cast<const abi::shared_ptr*>(items.begin);
    const auto* end = static_cast<const abi::shared_ptr*>(items.end);
    const size_t count = (end > begin) ? static_cast<size_t>(end - begin) : 0;

    // {"songList":[<item dict>,...]} -- the shape the player's dispatcher
    // walks. The items vector itself leaks (a dtor symbol we do not have);
    // the upstream wrapper makes the same trade.
    std::string json = "{\"songList\":[";
    bool any = false;
    for (size_t i = 0; i < count; i++) {
        void* dict = purchase_item_cfdictionary(begin[i].obj);
        if (!dict) continue;
        if (any) json += ',';
        cf_to_json(dict, &json, 0);
        any = true;
    }
    json += "]}";
    if (!any) {
        *error = "PurchaseResponse has no items (empty subDownload payload)";
        return false;
    }
    *body = std::move(json);
    return true;
}

static void adi_dispose_buffer(void* ptr) {
    using fn_dispose = int (*)(void*);
    fn_dispose dispose = (fn_dispose)dlsym(RTLD_DEFAULT, "jk24uiwqrg");
    if (dispose && ptr) {
        dispose(ptr);
    }
}

void Account::worker_main() {
    AuthRuntime& rt = AuthRuntime::instance();
    if (!rt.initialized() || !rt.request_ctx().obj) {
        // the deferred init runs HERE, on the flow's own thread: the ctx
        // and everything the 3.6.0 stack keeps per-thread land together
        extern bool auth_ensure_initialized(Loader&, const std::string&);
        if (!auth_ensure_initialized(*g_deferred_loader, g_deferred_libs_dir)) {
            finish_failed("auth runtime not initialized", -1);
            return;
        }
        rt = AuthRuntime::instance();
        if (!rt.initialized() || !rt.request_ctx().obj) {
            finish_failed("auth runtime not initialized", -1);
            return;
        }
    }
    const abi::shared_ptr req_ctx = rt.request_ctx();
    if (!req_ctx.obj) { return; }

    // A warm session from an earlier successful sign-in lets us harvest the
    // tokens without re-running the flow -- no new 2FA challenge. This is
    // what makes token-harvest iteration cheap.
    if (warm_session_present(rt.base_dir())) {
        Tokens t;
        std::string guid;
        auto parts = device_info_parts();
        guid = parts.size() >= 9 ? parts[8] : "0";
        if (harvest_tokens(req_ctx, guid, &t)) {
            t.apple_id = g_apple_id;
            auth_store_tokens(t);
            finish_authenticated(std::move(t));
            std::fprintf(stderr, "auth: warm session harvested the tokens\n");
            return;
        }
        std::fprintf(stderr, "auth: warm session present but harvest failed; running the flow\n");
    }

    // Stale session files confuse the flow; Apple's own login removes them.
    if (!rt.base_dir().empty()) {
        (void)!unlink((rt.base_dir() + "/STOREFRONT_ID").c_str());
        (void)!unlink((rt.base_dir() + "/MUSIC_TOKEN").c_str());
    }

    const AuthSymbols& s = g_auth;
    abi::shared_ptr flow;
    s.make_shared_AuthenticateFlow(&flow, &req_ctx);
    if (!flow.obj) {
        finish_failed("make_shared<AuthenticateFlow> returned null", -3);
        return;
    }
    s.AuthenticateFlow_run(flow.obj);

    abi::shared_ptr* resp = s.AuthenticateFlow_response(flow.obj);
    if (!resp || !resp->obj) {
        finish_failed("AuthenticateFlow::response() returned null", -4);
        return;
    }

    int resp_type = s.AR_responseType(resp->obj);
    if (resp_type == 4) {
        // The second-factor ask: the flow answered the SRP and now wants
        // the trusted-device code. The AuthKit shape is the code appended
        // to the password on a fresh flow -- the same dance the lite
        // wrapper walks. The anisette for the code-push hop comes from the
        // machine's own ADI: the app never uses an anisette server.
        {
            using fn_otp = int (*)(unsigned long long, unsigned char**, unsigned*,
                                   unsigned char**, unsigned*);
            fn_otp otp_request = (fn_otp)dlsym(RTLD_DEFAULT, "qi864985u0");
            if (otp_request) {
                unsigned char* otp = nullptr;
                unsigned otp_len = 0;
                unsigned char* mid = nullptr;
                unsigned mid_len = 0;
                int orc = otp_request((unsigned long long)-2, &mid, &mid_len, &otp, &otp_len);
                std::fprintf(stderr, "auth: the 2FA anisette from the ADI -> %d (otp %u, mid %u)\n",
                             orc, otp_len, mid_len);
                if (orc == 0 && otp && mid) {
                    static const char alphabet[] =
                        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
                    std::string otp_b64, mid_b64;
                    for (unsigned i = 0; i < otp_len; i += 3) {
                        unsigned v = (unsigned)otp[i] << 16;
                        if (i + 1 < otp_len) v |= (unsigned)otp[i + 1] << 8;
                        if (i + 2 < otp_len) v |= (unsigned)otp[i + 2];
                        otp_b64 += alphabet[(v >> 18) & 63];
                        otp_b64 += alphabet[(v >> 12) & 63];
                        otp_b64 += i + 1 < otp_len ? alphabet[(v >> 6) & 63] : '=';
                        otp_b64 += i + 2 < otp_len ? alphabet[v & 63] : '=';
                    }
                    for (unsigned i = 0; i < mid_len; i += 3) {
                        unsigned v = (unsigned)mid[i] << 16;
                        if (i + 1 < mid_len) v |= (unsigned)mid[i + 1] << 8;
                        if (i + 2 < mid_len) v |= (unsigned)mid[i + 2];
                        mid_b64 += alphabet[(v >> 18) & 63];
                        mid_b64 += alphabet[(v >> 12) & 63];
                        mid_b64 += i + 1 < mid_len ? alphabet[(v >> 6) & 63] : '=';
                        mid_b64 += i + 2 < mid_len ? alphabet[v & 63] : '=';
                    }
                    FILE* af = fopen("/tmp/daemon-anisette.txt", "w");
                    if (af) {
                        fprintf(af, "OTP=%s\nMACHINE=%s\n", otp_b64.c_str(), mid_b64.c_str());
                        fclose(af);
                        std::fprintf(stderr, "auth: the anisette written for the code push\n");
                    }
                    adi_dispose_buffer(otp);
                    adi_dispose_buffer(mid);
                }
            }
        }
        g_state = LoginState::Awaiting2FA;
        g_acct_cv.notify_all();
        const auto timeout = std::chrono::minutes(30);
        {
            std::unique_lock<std::mutex> g(g_acct_mu);
            g_2fa_cv.wait_for(g, timeout, [] { return g_2fa_submitted || g_aborted; });
        }
        if (!g_2fa_submitted || g_aborted) {
            finish_failed("the second factor was not entered in time", -6);
            return;
        }
        std::string pass2 = g_password + g_2fa_code;
        g_2fa_submitted = false;
        g_state = LoginState::InProgress;
        g_acct_cv.notify_all();

        // the fresh flow with the code appended to the password
        abi::shared_ptr flow2;
        s.make_shared_AuthenticateFlow(&flow2, &req_ctx);
        if (!flow2.obj) {
            finish_failed("make_shared<AuthenticateFlow> returned null", -3);
            return;
        }
        s.AuthenticateFlow_run(flow2.obj);
        abi::shared_ptr* resp2 = s.AuthenticateFlow_response(flow2.obj);
        if (!resp2 || !resp2->obj) {
            finish_failed("AuthenticateFlow::response() returned null", -4);
            return;
        }
        resp_type = s.AR_responseType(resp2->obj);
        if (resp_type != 6) {
            std::string msg;
            int code = 0;
            abi::shared_ptr* err = s.AR_error(resp2->obj);
            if (err && err->obj) {
                code = s.SEC_errorCode(err->obj);
                const char* what = s.SEC_what(err->obj);
                if (what) msg = what;
            }
            if (msg.empty()) {
                msg = "Apple returned response type " + std::to_string(resp_type) +
                      " after the second factor";
            }
            finish_failed(std::move(msg), code);
            return;
        }
        resp = resp2; // the success response of the second run
    }
    if (resp_type != 6) {
        std::string msg;
        int code = 0;
        abi::shared_ptr* err = s.AR_error(resp->obj);
        if (err && err->obj) {
            code = s.SEC_errorCode(err->obj);
            const char* what = s.SEC_what(err->obj);
            if (what) msg = what;
        }
        if (msg.empty()) {
            abi::std_string* customer = s.AR_customerMessage(resp->obj);
            if (customer) msg = read_std_string(customer);
        }
        if (msg.empty()) {
            msg = "Apple returned response type " + std::to_string(resp_type);
        }
        finish_failed(std::move(msg), code);
        return;
    }

    Tokens t;
    t.apple_id = g_apple_id;
    std::string guid;
    {
        // The device GUID string Apple's requests carry; fall back to the
        // android id from the tuple.
        auto parts = device_info_parts();
        guid = parts.size() >= 9 ? parts[8] : "0";
    }
    if (!harvest_tokens(req_ctx, guid, &t)) {
        finish_failed("token harvest failed after flow.run() succeeded", -5);
        return;
    }
    auth_store_tokens(t);
    finish_authenticated(std::move(t));
}

namespace {

// The cached FairPlay engine, keyed by the adam/uri pair. Guest shared_ptrs
// are released explicitly (the control blocks call Apple's own dtors).
struct FairPlayState {
    abi::shared_ptr key;
    abi::shared_ptr context;
    void* engine = nullptr;
    std::string adam_id;
    std::string uri;
};
FairPlayState g_fp;
std::mutex g_fp_mu;

void fp_reset_locked() {
    g_fp.key = abi::shared_ptr{};
    g_fp.context = abi::shared_ptr{};
    g_fp.engine = nullptr;
    g_fp.adam_id.clear();
    g_fp.uri.clear();
}

}  // namespace

bool fairplay_prepare(const std::string& adam_id, const std::string& uri,
                      std::string* key_out, std::string* error) {
    AuthRuntime& rt = AuthRuntime::instance();
    if (!rt.initialized()) {
        // The decrypt channel starts without a sign-in: bring the 3.6.0
        // runtime up here and let the cached mpl_db session carry the
        // account into getPersistentKey (the wrapper original's model).
        if (!g_deferred_loader ||
            !rt.initialize(*g_deferred_loader, g_deferred_libs_dir)) {
            *error = "auth_not_initialized";
            return false;
        }
        if (!rt.initialized()) {
            *error = "auth_init_failed";
            return false;
        }
    }
    if (!g_auth.SVFootHillSessionCtrl_instance ||
        !g_auth.SVFootHillSessionCtrl_getPersistentKey ||
        !g_auth.SVFootHillSessionCtrl_decryptContext ||
        !g_auth.SVFootHillPContext_kdContext || !g_auth.fp_sample_decrypt) {
        *error = "fairplay_symbols_missing";
        return false;
    }
    std::lock_guard<std::mutex> lock(g_fp_mu);
    if (g_fp.engine && g_fp.adam_id == adam_id && g_fp.uri == uri) {
        if (key_out && g_fp.key.obj) {
            *key_out = abi::read_std_string(*static_cast<abi::std_string*>(g_fp.key.obj));
        }
        return true;
    }
    fp_reset_locked();

    void* foothill = g_auth.SVFootHillSessionCtrl_instance();
    if (!foothill) {
        *error = "foothill_null";
        return false;
    }
    auto adam = abi::make_string_view(adam_id.c_str());
    auto uri_v = abi::make_string_view(uri.c_str());
    auto format = abi::make_string_view("com.apple.streamingkeydelivery");
    auto version = abi::make_string_view("1");
    auto server = abi::make_string_view(
        "https://play.itunes.apple.com/WebObjects/MZPlay.woa/music/fps");
    auto protocol = abi::make_string_view("simplified");
    auto cert = abi::make_string_view(kFpsCert);

    abi::shared_ptr key;
    g_auth.SVFootHillSessionCtrl_getPersistentKey(
        &key, foothill, &adam, &uri_v, &format, &version, &server, &protocol, &cert);
    if (!key.obj) {
        const int code =
            g_auth.SVFootHillSessionCtrl_error ? g_auth.SVFootHillSessionCtrl_error(foothill) : 0;
        *error = "get_persistent_key_failed(" + std::to_string(code) + ")";
        return false;
    }

    // decryptContext(string const&, SVDecryptorType const&, bool const&):
    // the pinned build ignores the type/flag, but the full ABI is supplied.
    int type = 0;
    std::uint8_t flag = 0;
    abi::shared_ptr context;
    g_auth.SVFootHillSessionCtrl_decryptContext(
        &context, foothill, static_cast<abi::std_string*>(key.obj), &type, &flag);
    if (!context.obj) {
        *error = "decrypt_context_failed";
        return false;
    }
    void** handle = g_auth.SVFootHillPContext_kdContext(context.obj);
    if (!handle || !*handle) {
        *error = "kd_context_failed";
        return false;
    }
    void* engine = nullptr;
    std::memcpy(&engine, *handle, sizeof engine);
    if (!engine) {
        *error = "kd_engine_null";
        return false;
    }

    g_fp.key = key;
    g_fp.context = context;
    g_fp.engine = engine;
    g_fp.adam_id = adam_id;
    g_fp.uri = uri;
    if (key_out) {
        *key_out = abi::read_std_string(*static_cast<abi::std_string*>(key.obj));
    }
    std::fprintf(stderr, "fairplay: context ready for %s (%s)\n", adam_id.c_str(), uri.c_str());
    return true;
}

bool fairplay_decrypt_batch(const std::string& adam_id, const std::string& uri,
                            std::vector<std::vector<std::uint8_t>> samples,
                            std::vector<std::vector<std::uint8_t>>* plaintexts,
                            std::string* error) {
    if (!fairplay_prepare(adam_id, uri, nullptr, error)) {
        return false;
    }
    std::lock_guard<std::mutex> lock(g_fp_mu);
    plaintexts->clear();
    plaintexts->reserve(samples.size());
    for (auto& chunk : samples) {
        if (chunk.empty()) {
            *error = "empty_sample";
            plaintexts->clear();
            return false;
        }
        // The kd engine's sample index is fixed at 5 (the wrapper original's
        // call): it selects the decoder slot, not the sample position.
        const long status = g_auth.fp_sample_decrypt(g_fp.engine, 5u, chunk.data(),
                                                     chunk.data(), chunk.size());
        if (status < 0) {
            *error = "fp_sample_decrypt_failed(" + std::to_string(status) + ")";
            plaintexts->clear();
            return false;
        }
        plaintexts->push_back(std::move(chunk));
    }
    return true;
}

// The playback lease: the store registers every playback per account, and
// the official clients set interrupts-other-devices -- the same-account
// conflict that pauses a phone elsewhere is exactly this request. The
// session and message are opaque here: buffers are over-allocated and the
// library's own ctors/dtors run in place, so the ABI stays theirs.
namespace {
struct LeaseMsgOpaque;
struct LeaseSessionOpaque;
struct LeaseResponseOpaque;

std::mutex g_lease_mu;
void* g_lease_session = nullptr;   // placement LeaseSessionOpaque
void* g_lease_msg_buf = nullptr;   // placement LeaseMsgOpaque buffer
// The message's owning shared_ptr -- the SAME control block the library
// holds a copy of. Whoever releases last runs the deleter exactly once;
// freeing the raw buffer here as well was a double free that aborted the
// daemon (bionic: "Invalid address passed to free") at every lease end --
// the device's amp_guest_bad_frame.
std::shared_ptr<LeaseMsgOpaque> g_lease_msg;
bool g_lease_waiting = false;
long g_lease_duration_secs = 0;
bool g_lease_ended = false;
std::condition_variable g_lease_cv;
std::mutex g_lease_cv_mu;

void lease_response_cb(const std::shared_ptr<LeaseResponseOpaque>& resp) {
    std::lock_guard<std::mutex> lk(g_lease_cv_mu);
    if (g_auth.PlaybackLeaseResponse_leaseDuration && resp) {
        g_lease_duration_secs =
            g_auth.PlaybackLeaseResponse_leaseDuration(resp.get());
        g_lease_ended = g_auth.PlaybackLeaseResponse_didEndLease(resp.get());
    }
    g_lease_waiting = false;
    g_lease_cv.notify_all();
    std::fprintf(stderr, "lease: response duration=%llds ended=%d\n",
                 (long long)g_lease_duration_secs, g_lease_ended ? 1 : 0);
}
}  // namespace

bool playback_lease_begin(const std::string& adam_id, std::string* error) {
    AuthRuntime& rt = AuthRuntime::instance();
    if (!rt.initialized()) {
        if (!g_deferred_loader ||
            !rt.initialize(*g_deferred_loader, g_deferred_libs_dir) ||
            !rt.request_ctx().obj) {
            *error = "auth runtime not initialized";
            return false;
        }
    }
    if (!g_auth.PlaybackLeaseMessage_ctor || !g_auth.PlaybackLeaseSession_ctor ||
        !g_auth.PlaybackLeaseSession_beginLease) {
        *error = "lease symbols missing";
        return false;
    }
    std::lock_guard<std::mutex> lock(g_lease_mu);
    if (g_lease_session) {
        return true; // a lease is already running for this process
    }
    long adam = 0;
    try {
        adam = std::stol(adam_id);
    } catch (...) {
        *error = "adam_id must be numeric";
        return false;
    }

    // The message: over-allocated, the library ctor in place.
    g_lease_msg_buf = ::operator new(8192);
    g_auth.PlaybackLeaseMessage_ctor(g_lease_msg_buf, &adam);
    g_auth.PlaybackLeaseMessage_setInterruptsOtherDevices(g_lease_msg_buf, true);

    // The session on our RequestContext.
    g_lease_session = ::operator new(16384);
    g_auth.PlaybackLeaseSession_ctor(g_lease_session, &rt.request_ctx());

    // beginLease takes the message by shared_ptr and a completion callback.
    // A custom-deleter shared_ptr keeps the library's dtor in charge; the
    // layout is the same libc++ the library was built with. The shared_ptr
    // lives in g_lease_msg -- the same control block the library copies --
    // so the buffer is freed exactly once, by whoever releases last.
    g_lease_msg = std::shared_ptr<LeaseMsgOpaque>(
        static_cast<LeaseMsgOpaque*>(g_lease_msg_buf), [](LeaseMsgOpaque* p) {
            if (g_auth.PlaybackLeaseMessage_dtor) {
                g_auth.PlaybackLeaseMessage_dtor(p);
            }
            ::operator delete(p);
        });
    std::function<void(const std::shared_ptr<LeaseResponseOpaque>&)> cb(lease_response_cb);

    {
        std::lock_guard<std::mutex> lk(g_lease_cv_mu);
        g_lease_waiting = true;
        g_lease_duration_secs = 0;
        g_lease_ended = false;
    }
    g_auth.PlaybackLeaseSession_beginLease(g_lease_session, &g_lease_msg, &cb);

    // The request runs on the library's own operation queue; the callback
    // signals us. The round trip is a TCG-speed network call: minutes of
    // patience, like the dispatch.
    std::unique_lock<std::mutex> lk(g_lease_cv_mu);
    bool settled = g_lease_cv.wait_for(lk, std::chrono::seconds(240),
                                       [] { return !g_lease_waiting; });
    if (!settled) {
        std::fprintf(stderr, "lease: no response in 240s\n");
        *error = "lease timeout";
        return false;
    }
    std::fprintf(stderr, "lease: begun for %s (%llds%s)\n", adam_id.c_str(),
                 (long long)g_lease_duration_secs,
                 g_lease_ended ? ", ended" : "");
    return true;
}

void playback_lease_stop(void) {
    std::lock_guard<std::mutex> lock(g_lease_mu);
    if (!g_lease_session) {
        return;
    }
    if (g_auth.PlaybackLeaseSession_cancelAll) {
        g_auth.PlaybackLeaseSession_cancelAll(g_lease_session);
    }
    if (g_auth.PlaybackLeaseSession_dtor) {
        g_auth.PlaybackLeaseSession_dtor(g_lease_session);
    }
    ::operator delete(g_lease_session);
    g_lease_session = nullptr;
    // The message belongs to the shared_ptr: release ours, and the deleter
    // runs when the library's copy goes too. Never free the raw buffer here
    // -- the library may still hold its copy, and freeing under it aborted
    // the daemon at every lease end.
    g_lease_msg.reset();
    g_lease_msg_buf = nullptr;
}

bool report_play_activity(const std::string& adam_id, std::string* error) {
    AuthRuntime& rt = AuthRuntime::instance();
    if (!rt.initialized()) {
        if (!g_deferred_loader ||
            !rt.initialize(*g_deferred_loader, g_deferred_libs_dir) ||
            !rt.request_ctx().obj) {
            *error = "auth runtime not initialized";
            return false;
        }
    }
    const abi::shared_ptr req_ctx = rt.request_ctx();

    // 1. The store's URL bag, fetched once per process: it names the
    // play-activity feed endpoint the official clients post to.
    static std::string feed_url;
    static bool bag_done = false;
    if (!bag_done) {
        bag_done = true;
        HTTPMessageHolder bag_msg;
        bag_msg.init(nullptr);
        g_auth.HTTPMessage_ctor_c1(bag_msg.sp.obj,
                                   std::string("https://init.itunes.apple.com/bag.xml?ix=6"),
                                   std::string("GET"));
        UrlResult bag = run_request(req_ctx, bag_msg, {});
        const std::string key = "play-activity-feed-request-post-url";
        size_t k = bag.body.find(key);
        if (bag.ok && k != std::string::npos) {
            size_t lt = bag.body.find("<string>", k);
            size_t gt = bag.body.find("</string>", lt);
            if (lt != std::string::npos && gt != std::string::npos && gt > lt) {
                feed_url = bag.body.substr(lt + 8, gt - lt - 8);
            }
        }
        std::fprintf(stderr, "play activity: feed url %s\n",
                     feed_url.empty() ? "(absent)" : feed_url.c_str());
    }
    if (feed_url.empty()) {
        *error = "play activity feed absent";
        return false;
    }

    // 2. The event: an Apple plist carrying what a play is known by here.
    // The official client's feed schema is richer; this is the honest core,
    // and a refusal costs a log line, never the playback.
    time_t now = time(nullptr);
    struct tm tm_utc;
    gmtime_r(&now, &tm_utc);
    char stamp[32];
    strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%SZ", &tm_utc);
    std::string body =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
        "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\"><dict>"
        "<key>adam-id</key><integer>" + adam_id + "</integer>"
        "<key>timestamp</key><date>" + stamp + "</date>"
        "</dict></plist>";

    HTTPMessageHolder msg;
    msg.init(nullptr);
    g_auth.HTTPMessage_ctor_c1(msg.sp.obj, feed_url, std::string("POST"));
    auto set_header = [](void* m, const char* k, const char* v) {
        auto kk = abi::make_string_view(k);
        auto vv = abi::make_string_view(v);
        g_auth.HTTPMessage_setHeader(m, &kk, &vv);
    };
    set_header(msg.sp.obj, "Content-Type", "application/x-apple-plist");
    set_header(msg.sp.obj, "X-Apple-Requesting-Bundle-Id", "com.apple.android.music");
    set_header(msg.sp.obj, "X-Apple-Requesting-Bundle-Version",
               "Music/4.9 Android/10 model/Samsung S9 build/7663313 (dt:66)");
    g_auth.HTTPMessage_setBodyData(msg.sp.obj, body.data(),
                                   static_cast<unsigned int>(body.size()));
    UrlResult r = run_request(req_ctx, msg, {});
    std::fprintf(stderr, "play activity: adam %s -> ok=%d reply=%.80s\n", adam_id.c_str(),
                 r.ok ? 1 : 0, r.body.c_str());
    if (!r.ok) {
        *error = "play activity post failed";
        return false;
    }
    return true;
}

bool Account::try_restore_cached_session() {
    AuthRuntime& rt = AuthRuntime::instance();
    if (!rt.initialized() || !warm_session_present(rt.base_dir())) {
        return false;
    }
    std::lock_guard<std::mutex> g(g_acct_mu);
    if (g_state != LoginState::LoggedOut) {
        return false;
    }
    if (g_worker.joinable()) {
        g_worker.join();
    }
    const abi::shared_ptr req_ctx = rt.request_ctx();
    if (!req_ctx.obj) {
        return false;
    }
    Tokens t;
    std::string guid;
    auto parts = device_info_parts();
    guid = parts.size() >= 9 ? parts[8] : "0";
    if (!harvest_tokens(req_ctx, guid, &t)) {
        std::fprintf(stderr, "auth: cached session present but token harvest failed\n");
        return false;
    }
    if (const char* label = std::getenv("AMP_APPLE_ID")) {
        if (label[0]) t.apple_id = label;
    }
    auth_store_tokens(t);
    g_tokens = std::move(t);
    g_apple_id = g_tokens.apple_id;
    g_state = LoginState::Authenticated;
    g_acct_cv.notify_all();
    std::fprintf(stderr, "auth: restored cached session (%s)\n", g_apple_id.c_str());
    return true;
}

// --- module-level glue ------------------------------------------------------

namespace {

Tokens g_stored_tokens;
std::mutex g_stored_mu;

}  // namespace

void auth_store_tokens(const Tokens& t) {
    std::lock_guard<std::mutex> g(g_stored_mu);
    g_stored_tokens = t;
}

bool auth_current_tokens(Tokens* out) {
    std::lock_guard<std::mutex> g(g_stored_mu);
    if (g_stored_tokens.dev_token.empty() && g_stored_tokens.music_user_token.empty()) {
        return false;
    }
    *out = g_stored_tokens;
    return true;
}

bool auth_bootstrap(Loader& loader, const std::string& libs_dir) {
    // The runtime's initialize is DEFERRED to the first login: the 3.6.0
    // stack keeps thread-local state (the Mescal session the anisette
    // calls ride), and the ctx built on the ipc thread left the flow's
    // thread with an empty one -- the flow failed before its first socket.
    g_deferred_loader = &loader;
    g_deferred_libs_dir = libs_dir;
    return true;
}

bool auth_ensure_initialized(Loader& loader, const std::string& libs_dir) {
    if (!AuthRuntime::instance().initialize(loader, libs_dir)) {
        return false;
    }
    // A warm session from a previous run means the daemon can answer /me
    // without a fresh sign-in; the account restores it in the background so
    // the first IPC answer is not delayed.
    std::thread([] { Account::instance().try_restore_cached_session(); }).detach();
    return true;
}

}  // namespace wrapper::apple

// Defined at file scope: the C entry the presentation interface holds.
extern "C" void amp_credentials_entry(const wrapper::apple::abi::shared_ptr* cred_request) {
    wrapper::apple::credentials_callback(cred_request);
}

// The dialog handler: auto-pick "Use Existing Apple ID" on "Sign In" and fire
// the response handler Apple handed us. The response handler is a
// shared_ptr<AndroidProtocolDialogResponseHandler> whose operator() sits at
// vtable slot 3 (after offset-to-top/typeinfo and the two destructor slots).
extern "C" void amp_dialog_entry(long long dialog_id,
                                 const wrapper::apple::abi::shared_ptr* dialog,
                                 const wrapper::apple::abi::shared_ptr* response_handler) {
    wrapper::apple::dialog_autopick(dialog_id, dialog, response_handler);
}

