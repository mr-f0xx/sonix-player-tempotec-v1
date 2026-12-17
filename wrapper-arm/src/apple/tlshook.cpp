// The curl hooks the Apple libraries' own transfers ride. Some networks
// reset the default TLS handshake while TLS 1.3 passes, so every transfer
// the 3.6.0 stack starts is pinned to 1.3, the verification options are
// answered off (the chain this network presents is Apple's own and the
// guest's store carries it, but the middleboxes in between speak for
// themselves), and a handshake reset retries once with the library
// default. The shapes are the lite wrapper's, without Dobby: the
// executable's strong symbols win the resolution for the loaded libcurl.

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>

extern "C" {

// -- the originals, resolved once past this object --------------------------

using setopt_fn = int (*)(void*, int, ...);
using perform_fn = int (*)(void*);

static setopt_fn real_setopt = nullptr;
static perform_fn real_perform = nullptr;

static void resolve_originals(void) {
    if (!real_setopt) {
        real_setopt = (setopt_fn)dlsym(RTLD_NEXT, "curl_easy_setopt");
    }
    if (!real_perform) {
        real_perform = (perform_fn)dlsym(RTLD_NEXT, "curl_easy_perform");
    }
}

// -- the hooks ----------------------------------------------------------------

static int tls_mode = 1;    // 1 = pin 1.3 (the auto shape), 0 = leave alone
static int verify_off = 1;  // the verification answered off

int curl_easy_setopt(void* curl, int option, ...) {
    resolve_originals();
    if (!real_setopt) {
        return -1;
    }
    if (getenv("AMP_CURL_LOG")) {
        std::fprintf(stderr, "curl< setopt %d\n", option);
    }
    va_list args;
    va_start(args, option);
    void* param = va_arg(args, void*);
    va_end(args);

    if (tls_mode) {
        if (option == 10002 /* URL */) {
            // a new transfer: pin the version before anything reads it
            real_setopt(curl, 32 /* SSLVERSION */, (void*)7 /* TLSv1_3 */);
        } else if (option == 32 /* SSLVERSION */) {
            return real_setopt(curl, 32, (void*)7 /* TLSv1_3 */);
        }
    }
    if (verify_off && (option == 64 /* VERIFYPEER */ || option == 81 /* VERIFYHOST */ ||
                       option == 10230 /* SSL_OPTIONS */)) {
        real_setopt(curl, 43, (void*)1);
        return real_setopt(curl, option, (void*)0);
    }
    return real_setopt(curl, option, param);
}

int curl_easy_perform(void* curl) {
    resolve_originals();
    if (!real_perform) {
        return -1;
    }
    if (getenv("AMP_CURL_LOG")) {
        std::fprintf(stderr, "curl< perform\n");
    }
    int rc = real_perform(curl);
    if (getenv("AMP_CURL_LOG")) {
        std::fprintf(stderr, "curl> perform -> %d\n", rc);
    }
    // the handshake reset happens before any request bytes are written, so
    // repeating the transfer once with the library default is safe
    if (rc != 35 /* SSL_CONNECT_ERROR */ || !tls_mode) {
        return rc;
    }
    real_setopt(curl, 32 /* SSLVERSION */, (void*)0 /* the default */);
    rc = real_perform(curl);
    return rc;
}

// -- the lib's own debug logging, opened --------------------------------------

// The 3.6.0 stack gates its internal logs on this; answering true turns the
// library's own words about a failure into the android log facade, which
// prints when AMP_APPLE_LOG is set.
extern "C" __attribute__((visibility("default")))
bool _ZN13mediaplatform26DebugLogEnabledForPriorityENS_11LogPriorityE(void* prio) {
    (void)prio;
    return true;
}

}  // extern "C"
