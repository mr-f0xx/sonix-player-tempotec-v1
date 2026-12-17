#include "provision.hpp"

#include "runtime.hpp"

#include <cstdio>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <random>
#include <string>

// libprovision's flow, on the libraries the guest already carries. The ADI
// entry points answer under consistent obfuscated names out of
// libstoreservicescore itself; the provisioning is the four-step walk Apple's
// own machine registration takes: the URL bag, a start post, the ADI's reply
// to it, an end post. Once the machine is provisioned, the login's own
// anisette calls succeed and the credentials loop ends.

namespace wrapper::apple {

namespace {

// -- the ADI entry point shapes --------------------------------------------

using fn_load_library = int (*)(const char*);
using fn_set_id = int (*)(const char*, unsigned);
using fn_set_path = int (*)(const char*);
using fn_u64 = int (*)(unsigned long long);
using fn_dispose = int (*)(void*);
using fn_provision_start = int (*)(unsigned long long, unsigned char*, unsigned,
                                   unsigned char**, unsigned*, unsigned*);
using fn_provision_end = int (*)(unsigned, unsigned char*, unsigned, unsigned char*, unsigned);

struct Adi {
    fn_load_library load_library = nullptr;
    fn_set_id set_android_id = nullptr;
    fn_set_path set_provisioning_path = nullptr;
    fn_u64 get_login_code = nullptr;
    fn_provision_start provisioning_start = nullptr;
    fn_provision_end provisioning_end = nullptr;
    fn_u64 provisioning_destroy = nullptr;
    fn_dispose dispose = nullptr;

    bool resolved() const {
        return load_library && set_android_id && set_provisioning_path && get_login_code &&
               provisioning_start && provisioning_end && provisioning_destroy && dispose;
    }
};

// The obfuscated names, as libprovision maps them.
struct AdiNames {
    const char* load_library;
    const char* set_android_id;
    const char* set_provisioning_path;
    const char* get_login_code;
    const char* provisioning_start;
    const char* provisioning_end;
    const char* provisioning_destroy;
    const char* dispose;
};

constexpr AdiNames kAdiNames = {
    "kq56gsgHG6",   // ADILoadLibraryWithPath
    "Sph98paBcz",   // ADISetAndroidID
    "nf92ngaK92",   // ADISetProvisioningPath
    "aslgmuibau",   // ADIGetLoginCode -- the isMachineProvisioned probe
    "rsegvyrt87",   // ADIProvisioningStart
    "uv5t6nhkui",   // ADIProvisioningEnd
    "fy34trz2st",   // ADIProvisioningDestroy
    "jk24uiwqrg",   // ADIDispose
};

bool adi_resolve(Adi* adi) {
    struct Map {
        const char* name;
        void** into;
    };
    const Map maps[] = {
        {kAdiNames.load_library, (void**)&adi->load_library},
        {kAdiNames.set_android_id, (void**)&adi->set_android_id},
        {kAdiNames.set_provisioning_path, (void**)&adi->set_provisioning_path},
        {kAdiNames.get_login_code, (void**)&adi->get_login_code},
        {kAdiNames.provisioning_start, (void**)&adi->provisioning_start},
        {kAdiNames.provisioning_end, (void**)&adi->provisioning_end},
        {kAdiNames.provisioning_destroy, (void**)&adi->provisioning_destroy},
        {kAdiNames.dispose, (void**)&adi->dispose},
    };
    for (const Map& m : maps) {
        *m.into = dlsym(RTLD_DEFAULT, m.name);
        if (!*m.into) {
            std::fprintf(stderr, "provision: %s not resolved\n", m.name);
            return false;
        }
    }
    return true;
}

// -- base64 ------------------------------------------------------------------

std::string base64_encode(const unsigned char* data, size_t len) {
    static const char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((len + 2) / 3 * 4);
    for (size_t i = 0; i < len; i += 3) {
        unsigned v = (unsigned)data[i] << 16;
        if (i + 1 < len) {
            v |= (unsigned)data[i + 1] << 8;
        }
        if (i + 2 < len) {
            v |= (unsigned)data[i + 2];
        }
        out += alphabet[(v >> 18) & 63];
        out += alphabet[(v >> 12) & 63];
        out += i + 1 < len ? alphabet[(v >> 6) & 63] : '=';
        out += i + 2 < len ? alphabet[v & 63] : '=';
    }
    return out;
}

std::string base64_decode(const std::string& in) {
    auto rank = [](char ch) -> int {
        if (ch >= 'A' && ch <= 'Z') return ch - 'A';
        if (ch >= 'a' && ch <= 'z') return ch - 'a' + 26;
        if (ch >= '0' && ch <= '9') return ch - '0' + 52;
        if (ch == '+') return 62;
        if (ch == '/') return 63;
        return -1;
    };
    std::string out;
    out.reserve(in.size() / 4 * 3);
    unsigned v = 0;
    int bits = 0;
    for (char ch : in) {
        int t = rank(ch);
        if (t < 0) {
            continue;
        }
        v = (v << 6) | (unsigned)t;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out += (char)((v >> bits) & 0xff);
        }
    }
    return out;
}

// -- the flat-plist field read ------------------------------------------------

std::string plist_field(const std::string& xml, const std::string& key) {
    std::string tag = "<key>" + key + "</key>";
    size_t at = xml.find(tag);
    if (at == std::string::npos) {
        return "";
    }
    at += tag.size();
    size_t vstart = xml.find('>', at);
    if (vstart == std::string::npos) {
        return "";
    }
    vstart += 1;
    size_t vend = xml.find('<', vstart);
    if (vend == std::string::npos) {
        return "";
    }
    return xml.substr(vstart, vend - vstart);
}

// -- the device identity (device.json's shape) ---------------------------------

struct DeviceIdentity {
    std::string uuid;          // uniqueDeviceIdentifier
    std::string client_info;   // serverFriendlyDescription
    std::string identifier;    // adiIdentifier: 4 bytes, lowercase hex
    std::string local_uuid;    // localUserUUID: 8 bytes, uppercase hex
};

DeviceIdentity device_identity(const std::string& base_dir,
                               const std::string& device_info) {
    DeviceIdentity id;
    const std::string path = base_dir + "/device.json";
    FILE* f = fopen(path.c_str(), "r");
    if (f) {
        char buf[1024] = "";
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        buf[n] = '\0';
        std::string text = buf;
        // the four fields, read the way they were written
        auto field = [&text](const char* key) {
            std::string tag = std::string("\"") + key + "\": \"";
            size_t at = text.find(tag);
            if (at == std::string::npos) {
                return std::string();
            }
            at += tag.size();
            size_t end = text.find('"', at);
            if (end == std::string::npos) {
                return std::string();
            }
            return text.substr(at, end - at);
        };
        id.uuid = field("UUID");
        id.client_info = field("clientInfo");
        id.identifier = field("identifier");
        id.local_uuid = field("localUUID");
    }
    if (id.uuid.empty() || id.identifier.empty() || id.local_uuid.empty()) {
        std::random_device rd;
        id.uuid = std::string();
        for (int i = 0; i < 32; i++) {
            if (i == 8 || i == 12 || i == 16 || i == 20) {
                id.uuid += '-';
            }
            char hex[] = "0123456789abcdef";
            id.uuid += hex[rd() & 15];
        }
        char lower[9] = "", upper[17] = "";
        for (int i = 0; i < 4; i++) {
            snprintf(lower + i * 2, 3, "%02x", rd() & 0xff);
        }
        for (int i = 0; i < 8; i++) {
            snprintf(upper + i * 2, 3, "%02X", rd() & 0xff);
        }
        id.identifier = lower;
        id.local_uuid = upper;
        if (id.client_info.empty()) {
            id.client_info = device_info;
        }
        FILE* w = fopen(path.c_str(), "w");
        if (w) {
            fprintf(w,
                    "{\"UUID\": \"%s\", \"clientInfo\": \"%s\", \"identifier\": \"%s\", "
                    "\"localUUID\": \"%s\"}\n",
                    id.uuid.c_str(), id.client_info.c_str(), id.identifier.c_str(),
                    id.local_uuid.c_str());
            fclose(w);
            std::fprintf(stderr, "provision: device identity created (%s)\n", path.c_str());
        }
    }
    return id;
}

// -- the guest's own libcurl, typed --------------------------------------------

using curl_init_t = void* (*)(void);
using curl_setopt_t = int (*)(void*, int, ...);
using curl_perform_t = int (*)(void*);
using curl_cleanup_t = void (*)(void*);
using curl_slist_append_t = void* (*)(void*, const char*);
using curl_slist_free_all_t = void (*)(void*);

struct Curl {
    curl_init_t init = nullptr;
    curl_setopt_t setopt = nullptr;
    curl_perform_t perform = nullptr;
    curl_cleanup_t cleanup = nullptr;
    curl_slist_append_t slist_append = nullptr;
    curl_slist_free_all_t slist_free_all = nullptr;

    bool resolve(void) {
        init = (curl_init_t)dlsym(RTLD_DEFAULT, "curl_easy_init");
        setopt = (curl_setopt_t)dlsym(RTLD_DEFAULT, "curl_easy_setopt");
        perform = (curl_perform_t)dlsym(RTLD_DEFAULT, "curl_easy_perform");
        cleanup = (curl_cleanup_t)dlsym(RTLD_DEFAULT, "curl_easy_cleanup");
        slist_append = (curl_slist_append_t)dlsym(RTLD_DEFAULT, "curl_slist_append");
        slist_free_all = (curl_slist_free_all_t)dlsym(RTLD_DEFAULT, "curl_slist_free_all");
        return init && setopt && perform && cleanup && slist_append && slist_free_all;
    }
};

size_t write_to_string(void* ptr, size_t size, size_t nmemb, void* user) {
    std::string* out = (std::string*)user;
    out->append((const char*)ptr, size * nmemb);
    return size * nmemb;
}

bool http_call(const Curl& curl, const char* label, const char* /*method*/, const std::string& url,
               const std::string& body, const std::string& device_id,
               const std::string& client_info, const std::string& local_user,
               std::string* answer) {
    void* h = curl.init();
    if (!h) {
        return false;
    }
    // Under qemu the bionic resolver has no netd behind it, so the test
    // drive pre-resolves the host on the host side; a real device's
    // resolver answers on its own and the variable stays unset.
    const char* dns_override = getenv("AMP_DNS_GSA");
    if (dns_override && dns_override[0]) {
        char resolve_entry[128];
        snprintf(resolve_entry, sizeof(resolve_entry), "gsa.apple.com:443:%s", dns_override);
        curl.setopt(h, 10229 /* RESOLVE */, resolve_entry);
    }
    curl.setopt(h, 10002 /* URL */, url.c_str());
    curl.setopt(h, 10018 /* USERAGENT */, "akd/1.0 CFNetwork/1404.0.5 Darwin/22.3.0");
    curl.setopt(h, 20011 /* WRITEFUNCTION */, (void*)&write_to_string);
    curl.setopt(h, 10001 /* WRITEDATA */, answer);
    curl.setopt(h, 64 /* SSL_VERIFYPEER */, 0);
    curl.setopt(h, 81 /* SSL_VERIFYHOST */, 0);
    curl.setopt(h, 13 /* TIMEOUT */, 30);

    void* headers = nullptr;
    char time_buf[64];
    {
        time_t now = time(nullptr);
        struct tm tm_utc;
        gmtime_r(&now, &tm_utc);
        strftime(time_buf, sizeof(time_buf), "%Y-%m-%dT%H:%M:%SZ", &tm_utc);
    }
    char h1[512], h2[512], h3[512], h4[256];
    snprintf(h1, sizeof(h1), "X-Mme-Device-Id: %s", device_id.c_str());
    snprintf(h2, sizeof(h2), "X-MMe-Client-Info: %s", client_info.c_str());
    snprintf(h3, sizeof(h3), "X-Apple-I-MD-LU: %s", local_user.c_str());
    snprintf(h4, sizeof(h4), "X-Apple-I-Client-Time: %s", time_buf);
    headers = curl.slist_append(headers, h1);
    headers = curl.slist_append(headers, h2);
    headers = curl.slist_append(headers, h3);
    headers = curl.slist_append(headers, h4);
    headers = curl.slist_append(headers, "X-Apple-Client-App-Name: Setup");
    headers = curl.slist_append(headers, "Content-Type: application/x-www-form-urlencoded");
    headers = curl.slist_append(headers, "Accept: text/x-xml-plist");
    curl.setopt(h, 10023 /* HTTPHEADER */, headers);
    if (!body.empty()) {
        // a body makes it the POST the dispatch endpoints take; the bag
        // lookup stays the GET it is. COPYPOSTFIELDS: the handle owns the
        // bytes, the caller's string may go.
        std::fprintf(stderr, "provision: %s POST body %zu bytes\n", label, body.size());
        curl.setopt(h, 47 /* POST */, 1);
        curl.setopt(h, 10165 /* COPYPOSTFIELDS */, body.c_str());
    }

    int rc = curl.perform(h);
    long code = 0;
    if (void* getinfo = dlsym(RTLD_DEFAULT, "curl_easy_getinfo")) {
        ((void (*)(void*, int, long*))getinfo)(h, 0x200002 /* RESPONSE_CODE */, &code);
    }
    curl.slist_free_all(headers);
    curl.cleanup(h);
    if (rc != 0) {
        std::fprintf(stderr, "provision: %s curl error %d\n", label, rc);
        return false;
    }
    std::fprintf(stderr, "provision: %s -> status %ld, %zu bytes %.120s\n", label, code,
                 answer->size(), answer->c_str());
    return true;
}

// -- the provisioning walk -------------------------------------------------------

bool fetch_url_bag(const Curl& curl, const DeviceIdentity& id, std::string* mid_start,
                   std::string* mid_finish) {
    std::string bag;
    // A local capture point for the test drive: point the walk at a netcat
    // and read the raw request the guest sends.
    const char* override_url = getenv("AMP_PROVISION_URL");
    if (override_url && override_url[0]) {
        *mid_start = override_url;
        *mid_finish = override_url;
        return true;
    }
    // The lookup refuses bare requests: the device identity IS the auth.
    if (!http_call(curl, "url bag", "GET",
                   "https://gsa.apple.com/grandslam/GsService2/lookup", "", id.uuid,
                   id.client_info, id.local_uuid, &bag)) {
        return false;
    }
    // the urls dict: the two dispatch endpoints by their bag keys
    *mid_start = plist_field(bag, "midStartProvisioning");
    *mid_finish = plist_field(bag, "midFinishProvisioning");
    if (mid_start->empty() || mid_finish->empty()) {
        std::fprintf(stderr, "provision: the bag carries no provisioning endpoints\n");
        return false;
    }
    return true;
}

}  // namespace

bool adi_ensure_provisioned(const std::string& base_dir, const std::string& libs_dir,
                            const std::string& android_id, const std::string& device_info) {
    // The obfuscated layers refuse everything (-45075) until their
    // JNI_OnLoad ran against a JavaVM: the fake one the loader carries, and
    // the CoreADI's own load, come before any ADI call.
    init_fake_jvm();
    {
        void* coreadi = dlopen((libs_dir + "/libCoreADI.so").c_str(), RTLD_NOW | RTLD_GLOBAL);
        if (!coreadi) {
            std::fprintf(stderr, "provision: libCoreADI: %s\n", dlerror());
            return false;
        }
        void* onload = dlsym(coreadi, "JNI_OnLoad");
        if (onload) {
            using jni_onload_t = int (*)(void*, void*);
            int rc = ((jni_onload_t)onload)(init_fake_vm(), nullptr);
            std::fprintf(stderr, "provision: JNI_OnLoad(CoreADI) -> %d\n", rc);
        }
    }

    Adi adi;
    if (!adi_resolve(&adi)) {
        std::fprintf(stderr, "provision: the ADI entry points are missing\n");
        return false;
    }

    Curl curl;
    if (!curl.resolve()) {
        std::fprintf(stderr, "provision: the guest's libcurl is not visible\n");
        return false;
    }

    // the ADI's own load: the libs dir is what ADILoadLibraryWithPath wants
    // (libprovision passes "lib/<arch>"); the provisioning files land in the
    // data dir beside the rest of the session state
    adi.load_library(libs_dir.c_str());
    adi.set_provisioning_path(base_dir.c_str());
    adi.set_android_id(android_id.c_str(), (unsigned)android_id.size());

    const long long ds_id = -2;  // the machine provisioning, no account
    int login_code = adi.get_login_code((unsigned long long)ds_id);
    std::fprintf(stderr, "provision: ADIGetLoginCode -> %d (0 provisioned, -45061 not)\n",
                 login_code);

    // the OTP probe: the login's anisette rides exactly this call, so a
    // failure here is the login's failure a hop before the network
    auto otp_probe = [&]() {
        using fn_otp = int (*)(unsigned long long, unsigned char**, unsigned*,
                               unsigned char**, unsigned*);
        fn_otp otp_request = (fn_otp)dlsym(RTLD_DEFAULT, "qi864985u0");
        if (!otp_request) {
            std::fprintf(stderr, "provision: ADIOTPRequest not resolved\n");
            return;
        }
        unsigned char* otp = nullptr;
        unsigned otp_len = 0;
        unsigned char* mid = nullptr;
        unsigned mid_len = 0;
        int orc = otp_request((unsigned long long)ds_id, &mid, &mid_len, &otp, &otp_len);
        std::fprintf(stderr, "provision: ADIOTPRequest -> %d (otp %u bytes, machine %u bytes)\n",
                     orc, otp_len, mid_len);
        if (orc == 0 && otp) {
            adi.dispose(otp);
        }
        if (orc == 0 && mid) {
            adi.dispose(mid);
        }
    };

    if (login_code == 0) {
        otp_probe();
        return true;
    }
    if (login_code != -45061) {
        otp_probe();
        std::fprintf(stderr, "provision: the ADI layer refuses (%d)\n", login_code);
        return false;
    }

    const DeviceIdentity id = device_identity(base_dir, device_info);
    std::fprintf(stderr, "provision: provisioning the machine (%s...)\n", id.uuid.c_str());

    std::string mid_start, mid_finish;
    if (!fetch_url_bag(curl, id, &mid_start, &mid_finish)) {
        return false;
    }

    // the start: an empty plist, the answer's spim feeds the ADI
    static const char* const kEmptyPlist =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
        "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\">\n<dict>\n\t<key>Header</key>\n\t<dict/>\n\t<key>Request</key>\n"
        "\t<dict/>\n</dict>\n</plist>\n";
    std::string start_answer;
    if (!http_call(curl, "midStartProvisioning", "POST", mid_start, kEmptyPlist, id.uuid,
                   id.client_info, id.local_uuid, &start_answer)) {
        return false;
    }
    std::string spim_b64 = plist_field(start_answer, "spim");
    if (spim_b64.empty()) {
        std::fprintf(stderr, "provision: no spim in the start answer\n");
        return false;
    }
    std::string spim = base64_decode(spim_b64);

    unsigned char* cpim = nullptr;
    unsigned cpim_len = 0;
    unsigned session = 0;
    int rc = adi.provisioning_start((unsigned long long)ds_id,
                                    (unsigned char*)spim.data(), (unsigned)spim.size(), &cpim,
                                    &cpim_len, &session);
    std::fprintf(stderr, "provision: ADIProvisioningStart -> %d (session %u, cpim %u bytes)\n",
                 rc, session, cpim_len);
    if (rc != 0 || !cpim) {
        return false;
    }

    // the end: the cpim rides back, the answer carries ptm + tk
    std::string end_body =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
        "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\">\n<dict>\n\t<key>Header</key>\n\t<dict/>\n\t<key>Request</key>\n"
        "\t<dict>\n\t\t<key>cpim</key>\n\t\t<string>" +
        base64_encode(cpim, cpim_len) + "</string>\n\t</dict>\n</dict>\n</plist>\n";
    adi.dispose(cpim);

    std::string end_answer;
    if (!http_call(curl, "midFinishProvisioning", "POST", mid_finish, end_body, id.uuid,
                   id.client_info, id.local_uuid, &end_answer)) {
        adi.provisioning_destroy(session);
        return false;
    }
    std::string ptm_b64 = plist_field(end_answer, "ptm");
    std::string tk_b64 = plist_field(end_answer, "tk");
    if (ptm_b64.empty() || tk_b64.empty()) {
        std::fprintf(stderr, "provision: no ptm/tk in the end answer\n");
        adi.provisioning_destroy(session);
        return false;
    }
    std::string ptm = base64_decode(ptm_b64);
    std::string tk = base64_decode(tk_b64);

    rc = adi.provisioning_end(session, (unsigned char*)ptm.data(), (unsigned)ptm.size(),
                              (unsigned char*)tk.data(), (unsigned)tk.size());
    std::fprintf(stderr, "provision: ADIProvisioningEnd -> %d\n", rc);
    if (rc != 0) {
        return false;
    }
    login_code = adi.get_login_code((unsigned long long)ds_id);
    std::fprintf(stderr, "provision: the machine is %s now (login code %d)\n",
                 login_code == 0 ? "PROVISIONED" : "still not provisioned", login_code);

    otp_probe();
    return login_code == 0;
}

}  // namespace wrapper::apple
