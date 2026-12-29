/*
 * Certificat client mTLS.
 *
 * - Enrolement : POST /api/enroll avec un jeton a usage unique ; le serveur
 *   renvoie le certificat (PEM) et la cle privee RSA (composants JWK).
 * - Stockage : la cle privee est importee dans un conteneur de cles machine
 *   (CryptoAPI, PROV_RSA_AES, CRYPT_MACHINE_KEYSET) protege par Windows ;
 *   seul le certificat public est ecrit dans data\agent.crt.
 * - Le certificat est aussi ajoute au magasin LocalMachine\MY.
 * - Desinstallation : certificat et conteneur de cles supprimes.
 */
#include "client.h"
#include <bcrypt.h>

static int pem_to_der(const char *pem, unsigned char *out, size_t outcap) {
    const char *begin = strstr(pem, "-----BEGIN CERTIFICATE-----");
    const char *end = strstr(pem, "-----END CERTIFICATE-----");
    char b64[8192];
    size_t o = 0;

    if (!begin || !end || end <= begin) return -1;
    begin += strlen("-----BEGIN CERTIFICATE-----");
    for (; begin < end && o + 1 < sizeof b64; begin++) {
        char c = *begin;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' ||
            c == '/' || c == '=') {
            b64[o++] = c;
        }
    }
    b64[o] = 0;
    return base64_decode(b64, out, outcap);
}

static int read_cert_der(unsigned char *out, size_t outcap) {
    HANDLE h;
    char buf[8192];
    DWORD got = 0;
    int n;

    h = CreateFileW(g_client.cert_path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return -1;
    if (!ReadFile(h, buf, sizeof buf - 1, &got, NULL)) {
        CloseHandle(h);
        return -1;
    }
    CloseHandle(h);
    buf[got] = 0;
    n = pem_to_der(buf, out, outcap);
    return n;
}

/* Copie un entier JWK (grand-boutiste) vers un champ CryptoAPI (petit-boutiste, taille fixe). */
static int be_to_le(const char *b64url, unsigned char *le, size_t le_len) {
    unsigned char be[512];
    int n = base64url_decode(b64url, be, sizeof be);
    size_t i;

    if (n <= 0 || (size_t)n > le_len) return 0;
    memset(le, 0, le_len);
    for (i = 0; i < (size_t)n; i++) le[i] = be[(size_t)n - 1 - i];
    return 1;
}

static int build_private_blob(const char *jn, const char *je, const char *jd, const char *jp, const char *jq,
                              const char *jdp, const char *jdq, const char *jqi, unsigned char **out,
                              size_t *outlen) {
    unsigned char n[512], e[16], d[512], p[256], q[256], dp[256], dq[256], qi[256];
    int nlen, elen, dlen, plen, qlen, dplen, dqlen, qilen;
    size_t half, total, off;
    unsigned char *blob;
    BLOBHEADER *hdr;
    RSAPUBKEY *pub;
    DWORD exp = 0;
    int i;

    nlen = base64url_decode(jn, n, sizeof n);
    elen = base64url_decode(je, e, sizeof e);
    dlen = base64url_decode(jd, d, sizeof d);
    plen = base64url_decode(jp, p, sizeof p);
    qlen = base64url_decode(jq, q, sizeof q);
    dplen = base64url_decode(jdp, dp, sizeof dp);
    dqlen = base64url_decode(jdq, dq, sizeof dq);
    qilen = base64url_decode(jqi, qi, sizeof qi);
    if (nlen <= 0 || elen <= 0 || dlen <= 0) return 0;
    half = (size_t)nlen / 2;
    if (half == 0 || (size_t)plen > half || (size_t)qlen > half || (size_t)dplen > half || (size_t)dqlen > half ||
        (size_t)qilen > half || (size_t)dlen > (size_t)nlen) {
        return 0;
    }
    for (i = 0; i < elen; i++) exp = (exp << 8) | e[i];

    total = sizeof(BLOBHEADER) + sizeof(RSAPUBKEY) + (size_t)nlen + half * 5 + (size_t)nlen;
    blob = (unsigned char *)calloc(1, total);
    if (!blob) return 0;
    hdr = (BLOBHEADER *)blob;
    hdr->bType = PRIVATEKEYBLOB;
    hdr->bVersion = 2;
    hdr->reserved = 0;
    hdr->aiKeyAlg = CALG_RSA_KEYX;
    pub = (RSAPUBKEY *)(blob + sizeof(BLOBHEADER));
    pub->magic = 0x32415352; /* "RSA2" */
    pub->bitlen = (DWORD)(nlen * 8);
    pub->pubexp = exp;

    off = sizeof(BLOBHEADER) + sizeof(RSAPUBKEY);
    if (!be_to_le(jn, blob + off, (size_t)nlen)) goto fail;
    off += (size_t)nlen;
    if (!be_to_le(jp, blob + off, half)) goto fail;
    off += half;
    if (!be_to_le(jq, blob + off, half)) goto fail;
    off += half;
    if (!be_to_le(jdp, blob + off, half)) goto fail;
    off += half;
    if (!be_to_le(jdq, blob + off, half)) goto fail;
    off += half;
    if (!be_to_le(jqi, blob + off, half)) goto fail;
    off += half;
    if (!be_to_le(jd, blob + off, (size_t)nlen)) goto fail;
    *out = blob;
    *outlen = total;
    return 1;
fail:
    free(blob);
    return 0;
}

static int import_key_container(const wchar_t *container, const unsigned char *blob, size_t bloblen) {
    HCRYPTPROV prov = 0;
    HCRYPTKEY key = 0;
    int ok = 0;

    if (!CryptAcquireContextW(&prov, container, MS_ENH_RSA_AES_PROV_W, PROV_RSA_AES,
                              CRYPT_NEWKEYSET | CRYPT_MACHINE_KEYSET)) {
        if ((HRESULT)GetLastError() == NTE_EXISTS) {
            HCRYPTPROV old = 0;
            if (CryptAcquireContextW(&old, container, MS_ENH_RSA_AES_PROV_W, PROV_RSA_AES, CRYPT_MACHINE_KEYSET)) {
                CryptReleaseContext(old, 0);
            }
            if (CryptAcquireContextW(&old, container, MS_ENH_RSA_AES_PROV_W, PROV_RSA_AES,
                                     CRYPT_DELETEKEYSET | CRYPT_MACHINE_KEYSET)) {
                CryptReleaseContext(old, 0);
            }
            CryptAcquireContextW(&prov, container, MS_ENH_RSA_AES_PROV_W, PROV_RSA_AES,
                                 CRYPT_NEWKEYSET | CRYPT_MACHINE_KEYSET);
        }
    }
    if (!prov) return 0;
    if (CryptImportKey(prov, blob, (DWORD)bloblen, 0, 0, &key)) {
        ok = 1;
        CryptDestroyKey(key);
    }
    CryptReleaseContext(prov, 0);
    return ok;
}

static int attach_key_info(PCCERT_CONTEXT cert, const wchar_t *container) {
    CRYPT_KEY_PROV_INFO info;
    memset(&info, 0, sizeof info);
    info.pwszContainerName = (LPWSTR)container;
    info.pwszProvName = (LPWSTR)MS_ENH_RSA_AES_PROV_W;
    info.dwProvType = PROV_RSA_AES;
    info.dwFlags = CRYPT_MACHINE_KEYSET;
    info.cProvParam = 0;
    info.rgProvParam = NULL;
    info.dwKeySpec = AT_KEYEXCHANGE;
    return CertSetCertificateContextProperty(cert, CERT_KEY_PROV_INFO_PROP_ID, 0, &info);
}

static void add_to_store(PCCERT_CONTEXT cert) {
    HCERTSTORE store = CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0, CERT_SYSTEM_STORE_LOCAL_MACHINE, L"MY");
    if (!store) return;
    CertAddCertificateContextToStore(store, cert, CERT_STORE_ADD_REPLACE_EXISTING, NULL);
    CertCloseStore(store, 0);
}

static int save_cert_pem(const char *pem) {
    HANDLE h;
    DWORD wrote = 0;
    size_t len = strlen(pem);

    h = CreateFileW(g_client.cert_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    if (!WriteFile(h, pem, (DWORD)len, &wrote, NULL) || wrote != (DWORD)len) {
        CloseHandle(h);
        return 0;
    }
    CloseHandle(h);
    return 1;
}

/* Installe une reponse d'enrolement JSON (cert + cle JWK) dans le magasin
 * Windows et enregistre agent.ini / agent.crt. */
static int install_enrollment(const char *resp, const char *server_utf8, const char *name_utf8) {
    char host[256], name_local[200], hostname[128];
    char id[64], cert_pem[4096], jn[512], je[64], jd[512], jp[256], jq[256], jdp[256], jdq[256], jqi[256];
    char cname[80];
    unsigned char der[4096];
    unsigned char *blob = NULL;
    size_t bloblen = 0;
    int derlen;
    PCCERT_CONTEXT cert = NULL;
    char *end;

    if (!server_utf8 || !parse_server_url(server_utf8, host, sizeof host, &g_client.port, &g_client.tls)) {
        print_cli("Adresse serveur invalide.");
        return 0;
    }
    if (TLS_PIN[0] && !g_client.tls) {
        print_cli("Adresse refusee : HTTPS obligatoire (certificat epingle).");
        return 0;
    }
    snprintf(g_client.server, sizeof g_client.server, "%s", server_utf8);
    to_wide(host, g_client.whost, 256);
    to_wide(server_utf8, g_client.w_server, 512);

    if (name_utf8 && name_utf8[0]) snprintf(name_local, sizeof name_local, "%s", name_utf8);
    else if (get_host_name(hostname, sizeof hostname)) snprintf(name_local, sizeof name_local, "%s", hostname);
    else snprintf(name_local, sizeof name_local, "poste");

    end = (char *)resp + strlen(resp);
    if (!json_get(resp, end, "id", id, sizeof id) || !json_get(resp, end, "cert", cert_pem, sizeof cert_pem) ||
        !json_get(resp, end, "n", jn, sizeof jn) || !json_get(resp, end, "e", je, sizeof je) ||
        !json_get(resp, end, "d", jd, sizeof jd) || !json_get(resp, end, "p", jp, sizeof jp) ||
        !json_get(resp, end, "q", jq, sizeof jq) || !json_get(resp, end, "dp", jdp, sizeof jdp) ||
        !json_get(resp, end, "dq", jdq, sizeof jdq) || !json_get(resp, end, "qi", jqi, sizeof jqi)) {
        print_cli("Reponse d'enrolement illisible.");
        return 0;
    }
    derlen = pem_to_der(cert_pem, der, sizeof der);
    if (derlen <= 0) {
        print_cli("Certificat recu illisible.");
        return 0;
    }
    if (!build_private_blob(jn, je, jd, jp, jq, jdp, jdq, jqi, &blob, &bloblen)) {
        print_cli("Cle privee recue illisible.");
        return 0;
    }
    snprintf(g_client.id, sizeof g_client.id, "%s", id);
    snprintf(g_client.name, sizeof g_client.name, "%s", name_local);
    snprintf(cname, sizeof cname, "DisViewerAgent-%s", id);
    to_wide(cname, g_client.cert_container, 80);
    if (!g_client.mutex[0]) snprintf(g_client.mutex, sizeof g_client.mutex, "%s", DEFAULT_MUTEX);

    if (!import_key_container(g_client.cert_container, blob, bloblen)) {
        free(blob);
        print_cli("Impossible d'enregistrer la cle privee (droits administrateur requis).");
        return 0;
    }
    free(blob);

    cert = CertCreateCertificateContext(X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, der, (DWORD)derlen);
    if (!cert || !attach_key_info(cert, g_client.cert_container)) {
        if (cert) CertFreeCertificateContext(cert);
        print_cli("Impossible d'associer le certificat a la cle.");
        return 0;
    }
    add_to_store(cert);
    CertFreeCertificateContext(cert);
    if (!save_cert_pem(cert_pem) || !client_save_config()) {
        print_cli("Impossible d'enregistrer la configuration dans %ls.", g_client.data_dir);
        return 0;
    }
    print_cli("Poste enrole : id %s (%s). Certificat stocke dans le magasin Windows, cle protegee par Windows.",
              id, name_local);
    return 1;
}

int cert_enroll(const wchar_t *server, const wchar_t *token, const wchar_t *name) {
    char server_utf8[512], token_utf8[256], name_utf8[200];
    char hostname[128], os_name[64];
    char json[2048], resp[32768];
    int status;

    wide_to_utf8(server, server_utf8, sizeof server_utf8);
    wide_to_utf8(token, token_utf8, sizeof token_utf8);
    if (!get_host_name(hostname, sizeof hostname)) snprintf(hostname, sizeof hostname, "poste");
    if (name && name[0]) wide_to_utf8(name, name_utf8, sizeof name_utf8);
    else snprintf(name_utf8, sizeof name_utf8, "%s", hostname);
    get_os_name(os_name, sizeof os_name);
    {
        char ehost[256], ename[400], eos[128];
        json_escape(hostname, ehost, sizeof ehost);
        json_escape(name_utf8, ename, sizeof ename);
        json_escape(os_name, eos, sizeof eos);
        snprintf(json, sizeof json,
                 "{\"token\":\"%s\",\"hostname\":\"%s\",\"name\":\"%s\",\"os\":\"%s\",\"arch\":\"%s\"}",
                 token_utf8, ehost, ename, eos, ARCH_NAME);
    }
    status = net_post_json("/api/enroll", json, 0, resp, sizeof resp);
    if (status != 200) {
        print_cli("Enrolement refuse (HTTP %d) : %s", status, resp[0] ? resp : "serveur injoignable");
        return 0;
    }
    return install_enrollment(resp, server_utf8, name_utf8);
}

int cert_import_file(const wchar_t *path, const char *server_utf8, const char *name_utf8) {
    HANDLE h;
    char *buf;
    DWORD size, got = 0;
    int ok;

    h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        print_cli("Fichier d'enrolement illisible : %ls", path);
        return 0;
    }
    size = GetFileSize(h, NULL);
    if (size == INVALID_FILE_SIZE || size == 0 || size > 65536) {
        CloseHandle(h);
        print_cli("Fichier d'enrolement invalide ou trop grand.");
        return 0;
    }
    buf = (char *)malloc(size + 1);
    if (!buf) {
        CloseHandle(h);
        return 0;
    }
    if (!ReadFile(h, buf, size, &got, NULL)) {
        CloseHandle(h);
        free(buf);
        return 0;
    }
    CloseHandle(h);
    buf[got] = 0;
    ok = install_enrollment(buf, server_utf8, name_utf8);
    free(buf);
    if (ok) {
        /* La cle privee ne doit pas rester en clair sur le disque. */
        DeleteFileW(path);
    }
    return ok;
}

int cert_load(void) {
    unsigned char der[4096];
    int derlen;
    PCCERT_CONTEXT cert;
    const wchar_t *container = g_client.cert_container[0] ? g_client.cert_container : L"DisViewerAgent";
    HCRYPTPROV prov = 0;
    HCRYPTKEY key = 0;

    derlen = read_cert_der(der, sizeof der);
    if (derlen <= 0) return 0;
    cert = CertCreateCertificateContext(X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, der, (DWORD)derlen);
    if (!cert) return 0;
    if (!attach_key_info(cert, container)) {
        CertFreeCertificateContext(cert);
        return 0;
    }
    /* Verifie que la cle privee est bien accessible. */
    if (!CryptAcquireContextW(&prov, container, MS_ENH_RSA_AES_PROV_W, PROV_RSA_AES, CRYPT_MACHINE_KEYSET) ||
        !CryptGetUserKey(prov, AT_KEYEXCHANGE, &key)) {
        if (prov) CryptReleaseContext(prov, 0);
        CertFreeCertificateContext(cert);
        return 0;
    }
    CryptDestroyKey(key);
    CryptReleaseContext(prov, 0);
    add_to_store(cert);
    g_client.cert_ctx = cert;
    return 1;
}

void cert_unload(void) {
    if (g_client.cert_ctx) {
        CertFreeCertificateContext(g_client.cert_ctx);
        g_client.cert_ctx = NULL;
    }
}

void cert_uninstall(void) {
    unsigned char der[4096];
    int derlen = read_cert_der(der, sizeof der);
    const wchar_t *container = g_client.cert_container[0] ? g_client.cert_container : L"DisViewerAgent";
    HCRYPTPROV prov = 0;

    if (derlen > 0) {
        PCCERT_CONTEXT cert =
            CertCreateCertificateContext(X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, der, (DWORD)derlen);
        if (cert) {
            HCERTSTORE store =
                CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0, CERT_SYSTEM_STORE_LOCAL_MACHINE, L"MY");
            if (store) {
                PCCERT_CONTEXT found = CertFindCertificateInStore(
                    store, X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, 0, CERT_FIND_EXISTING, cert, NULL);
                if (found) {
                    CertDeleteCertificateFromStore(found);
                }
                CertCloseStore(store, 0);
            }
            CertFreeCertificateContext(cert);
        }
    }
    if (CryptAcquireContextW(&prov, container, MS_ENH_RSA_AES_PROV_W, PROV_RSA_AES,
                             CRYPT_DELETEKEYSET | CRYPT_MACHINE_KEYSET)) {
        CryptReleaseContext(prov, 0);
    }
    DeleteFileW(g_client.cert_path);
}

PCCERT_CONTEXT cert_context(void) {
    return g_client.cert_ctx;
}
