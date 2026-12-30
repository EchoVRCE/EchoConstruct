#include "nevr_internal.hpp"

#include <windows.h>
#include <softpub.h>
#include <wincrypt.h>
#include <wintrust.h>

#include <cstdio>

#include <echo/foundation/primitives.hpp>

#pragma comment(lib, "wintrust")
#pragma comment(lib, "crypt32")

namespace echo::nevr {

Result<std::string> verify_authenticode(const std::filesystem::path& file) {
    const std::wstring wide = file.wstring();
    WINTRUST_FILE_INFO file_info{};
    file_info.cbStruct = sizeof file_info;
    file_info.pcwszFilePath = wide.c_str();

    WINTRUST_DATA data{};
    data.cbStruct = sizeof data;
    data.dwUIChoice = WTD_UI_NONE;
    // The manifest sha256 already pins these bytes; revocation would need the network and would make an
    // offline repair fail, so the chain is checked from the local store only.
    data.fdwRevocationChecks = WTD_REVOKE_NONE;
    data.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL | WTD_DISABLE_MD2_MD4;
    data.dwUnionChoice = WTD_CHOICE_FILE;
    data.pFile = &file_info;
    data.dwStateAction = WTD_STATEACTION_VERIFY;

    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    const LONG status = WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &data);

    std::string signer;
    if (status == ERROR_SUCCESS) {
        if (CRYPT_PROVIDER_DATA* provider = WTHelperProvDataFromStateData(data.hWVTStateData)) {
            if (CRYPT_PROVIDER_SGNR* sgnr = WTHelperGetProvSignerFromChain(provider, 0, FALSE, 0)) {
                if (sgnr->csCertChain > 0 && sgnr->pasCertChain && sgnr->pasCertChain[0].pCert) {
                    wchar_t name[256];
                    if (CertGetNameStringW(sgnr->pasCertChain[0].pCert, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, name, 256) > 1) {
                        signer = path_utf8(std::filesystem::path(name));
                    }
                }
            }
        }
    }
    data.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &data);

    const std::string subject = path_utf8(file);
    switch (status) {
        case ERROR_SUCCESS:
            if (signer.empty()) signer = "(signer name unreadable)";
            return signer;
        case TRUST_E_NOSIGNATURE:
        case TRUST_E_SUBJECT_FORM_UNKNOWN:
        case TRUST_E_PROVIDER_UNKNOWN:
            return fail<std::string>("NEVR.AUTHENTICODE.NOT_SIGNED", subject + " is not signed.", subject);
        default: {
            char code[16];
            std::snprintf(code, sizeof code, "0x%08lX", static_cast<unsigned long>(status));
            return fail<std::string>("NEVR.AUTHENTICODE.INVALID", subject + " has a signature Windows does not trust (" + code + ").",
                                     subject);
        }
    }
}

}  // namespace echo::nevr
