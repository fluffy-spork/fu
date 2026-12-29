#pragma once

#include <openssl/err.h>
#include <openssl/pkcs12.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <openssl/bio.h>
#include <openssl/pem.h>


typedef struct {
    error_t error;

    SSL * _ssl;
} tls_t;


//typedef struct {
//    X509 * _x509;
//} certificate_tls_t;


struct {
    SSL_CTX * ssl_ctx;
} _tls;


#define error_log_tls(void) \
    _error_log_tls(__FILE__, __func__, __LINE__);

void
_error_log_tls(const char * file, const char * function, s64 line)
{
    unsigned long err = 0;
    while ((err = ERR_get_error())) {
        const char * reason = ERR_reason_error_string(err);
        if (!reason) {
            reason = "unknown error";
        }
        _log(plog, reason, strlen(reason), "tls", 3, err, file, function, line);
    }
}


X509 *
_new_x509_tls(const blob_t * name, const X509 * ca_x509)
{
    EVP_PKEY *pkey = EVP_EC_gen("P-256");

    X509 * x509 = X509_new();

    X509_set_version(x509, 2); // X.509 v3
    ASN1_INTEGER_set_uint64(X509_get_serialNumber(x509), random_u64_fu()); // Set serial number

    X509_NAME * subject = X509_get_subject_name(x509);
    X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC, (unsigned char *)cstr_blob(name), -1, -1, 0);

    // TODO(jason): not correct for client auth certs
    blob_t * alt_name = stk_blob(128);
    add_cstr_blob(alt_name, "DNS:");
    add_blob(alt_name, name);

    X509_EXTENSION * subject_alt_name = NULL;
    subject_alt_name = X509V3_EXT_nconf_nid(NULL, NULL, NID_subject_alt_name, cstr_blob(alt_name));
    X509_add_ext(x509, subject_alt_name, -1);
    X509_EXTENSION_free(subject_alt_name);

    if (ca_x509) {
        X509_set_issuer_name(x509, X509_get_subject_name(ca_x509));
    }
    else {
        X509_set_issuer_name(x509, subject);
    }

    X509_set_pubkey(x509, pkey);

    X509_gmtime_adj(X509_get_notBefore(x509), 0); // Now
    X509_gmtime_adj(X509_get_notAfter(x509), 365 * 24 * 60 * 60); // 1 year validity

    return x509;
}


error_t
write_pem_x509_tls(X509 * cert, blob_t * pem)
{
    BIO *bio = BIO_new(BIO_s_mem());
    if (!bio) {
        return -1;
    }

    if (!PEM_write_bio_X509(bio, cert)) {
        BIO_free_all(bio);
        return -1;
    }

    // Get the pointer to the memory buffer and the length
    // The buffer is managed by the BIO and should not be freed directly
    char *pem_data;
    long len = BIO_get_mem_data(bio, &pem_data);
    if (write_blob(pem, pem_data, len) == -1) {
        return -1;
    }

    BIO_free_all(bio);

    return 0;
}


error_t
new_client_certificate_tls(blob_t * fingerprint, blob_t * p12_out)
{
    blob_t * ca_p12 = new_state_path_app(B("ca.p12"));
    const char * pass = "foobar";

    // load pkcs12
    BIO * bio = BIO_new_file(cstr_blob(ca_p12), "r");

    // read the p12
    PKCS12 * p12 = d2i_PKCS12_bio(bio, NULL);
    if (!p12) {
        fail_log("unable to load CA p12");
        error_log_tls();
        return -1;
    }

    if (bio) BIO_free_all(bio);

    EVP_PKEY * pkey_ca;
    X509 * cert_ca;
    if (!PKCS12_parse(p12, pass, &pkey_ca, &cert_ca, NULL)) {
        fail_log("unable to parse CA p12");
        error_log_tls();
        return -1;
    }

    blob_t * name = stk_blob(32);
    add_u64_blob(name, random_u64_fu());
    if (name->error) {
        debug_s64(name->error);
    }
    debug_blob(name);

    X509 * cert_client = _new_x509_tls(name, cert_ca);

    // add client auth extension key usage
    X509_EXTENSION * client_auth = NULL;
    client_auth = X509V3_EXT_nconf_nid(NULL, NULL, NID_ext_key_usage, "clientAuth");
    X509_add_ext(cert_client, client_auth, -1);
    X509_EXTENSION_free(client_auth);

    // sign cert
    X509_sign(cert_client, pkey_ca, EVP_sha256());

    EVP_PKEY * pkey_client = X509_get0_pubkey(cert_client);
    // write p12
    PKCS12 * pkcs12 = PKCS12_create(NULL, NULL, pkey_client, cert_client, NULL, 0, 0, 0, 0, 0);

    bio = BIO_new(BIO_s_mem());
    if (!bio) {
        return -1;
    }

    i2d_PKCS12_bio(bio, pkcs12);

    char * data;
    long len = BIO_get_mem_data(bio, &data);
    if (write_blob(p12_out, data, len) == -1) {
        return -1;
    }

    unsigned int fing_len = fingerprint->capacity;
    if (!X509_digest(cert_client, EVP_sha256(), fingerprint->data, &fing_len)) {
        error_log_tls();
        return -1;
    }
    fingerprint->size = fing_len;

    BIO_free_all(bio);
    X509_free(cert_client);

    free_blob(ca_p12);

    return 0;
}


error_t
init_server_tls(const blob_t * hostname, blob_t * pem_cert_ca)
{
    /*
     * An SSL_CTX holds shared configuration information for multiple
     * subsequent per-client SSL connections.
     */
    SSL_CTX * ctx = SSL_CTX_new(TLS_server_method());
    if (ctx == NULL) {
//        ERR_print_errors_fp(stderr);
        fail_log("Failed to create server SSL_CTX");
        error_log_tls();
        exit(EXIT_FAILURE);
    }

    /*
     * TLS versions older than TLS 1.2 are deprecated by IETF and SHOULD
     * be avoided if possible.
     */
    if (!SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION)) {
        SSL_CTX_free(ctx);
//        ERR_print_errors_fp(stderr);
        fail_log("Failed to set the minimum TLS protocol version");
        error_log_tls();
        exit(EXIT_FAILURE);
    }

    SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_OFF);

    // disable session tickets in tls 1.3 because for unknown reasons
    // SSL_OP_NO_TICKET doesn't do that???
    SSL_CTX_set_num_tickets(ctx, 0);

    SSL_CTX_set_security_level(ctx, 3);

    /*
     * Tolerate clients hanging up without a TLS "shutdown".  Appropriate in all
     * application protocols which perform their own message "framing", and
     * don't rely on TLS to defend against "truncation" attacks.
     */
    long opts = SSL_OP_IGNORE_UNEXPECTED_EOF;

    /*
     * Block potential CPU-exhaustion attacks by clients that request frequent
     * renegotiation.  This is of course only effective if there are existing
     * limits on initial full TLS handshake or connection rates.
     */
    opts |= SSL_OP_NO_RENEGOTIATION;

    // disable tls 1.2 session tickets
    opts |= SSL_OP_NO_TICKET;

    /*
     * Most servers elect to use their own cipher or group preference rather
     * than that of the client.
     */
    opts |= SSL_OP_CIPHER_SERVER_PREFERENCE;

    /* Apply the selection options */
    SSL_CTX_set_options(ctx, opts);

    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);

    _tls.ssl_ctx = ctx;

    blob_t * ca_p12 = new_state_path_app(B("ca.p12"));
    const char * pass = "foobar";

//    debug_blob(ca_p12);

    if (read_access_file_fu(ca_p12)) {
        error_log_tls();

        blob_t * ca_name = stk_blob(255);
        add_blob(ca_name, B("ca."));
        add_blob(ca_name, hostname);

        X509 * cert = _new_x509_tls(ca_name, NULL);

        X509_EXTENSION * basic_constraints = NULL;
        basic_constraints = X509V3_EXT_nconf_nid(NULL, NULL, NID_basic_constraints, "CA:TRUE");
        X509_add_ext(cert, basic_constraints, -1);
        X509_EXTENSION_free(basic_constraints);

        EVP_PKEY * pkey = X509_get_pubkey(cert);
        X509_sign(cert, pkey, EVP_sha256());

        PKCS12 * pkcs12 = PKCS12_create(pass, "ca", pkey, cert, NULL, 0, 0, 0, 0, 0);
        EVP_PKEY_free(pkey);

        BIO * bio = BIO_new_file(cstr_blob(ca_p12), "w");
        i2d_PKCS12_bio(bio, pkcs12);

        BIO_free_all(bio);
        X509_free(cert);

        info_log("CA cert created");
    }

    // load pkcs12
    BIO * bio = BIO_new_file(cstr_blob(ca_p12), "r");

    // read the p12
    PKCS12 * p12 = d2i_PKCS12_bio(bio, NULL);
    if (!p12) {
        fail_log("unable to load CA p12");
        error_log_tls();
        exit(EXIT_FAILURE);
    }

    if (bio) BIO_free_all(bio);

    EVP_PKEY * pkey_ca;
    X509 * cert_ca;
    if (!PKCS12_parse(p12, pass, &pkey_ca, &cert_ca, NULL)) {
        fail_log("unable to parse CA p12");
        error_log_tls();
        exit(EXIT_FAILURE);
    }

    X509_STORE * store = SSL_CTX_get_cert_store(ctx);
    if (X509_STORE_add_cert(store, cert_ca) != 1) {
        fail_log("unable add CA cert to trust store");
        error_log_tls();
        exit(EXIT_FAILURE);
    }

    if (write_pem_x509_tls(cert_ca, pem_cert_ca)) {
        errno = ENOSPC;
        return -1;
    }

    if (!SSL_CTX_add_client_CA(ctx, cert_ca)) {
        error_log_tls();
        exit(EXIT_FAILURE);
    }

    // gen ephemeral server cert
    X509 * server = _new_x509_tls(hostname, cert_ca);

    X509_sign(server, pkey_ca, EVP_sha256());

    EVP_PKEY * pkey = X509_get0_pubkey(server);
    SSL_CTX_use_cert_and_key(ctx, server, pkey, NULL, 1);

    free_blob(ca_p12);

    error_log_tls();

    return 0;
}



tls_t *
new_server_tls()
{
    tls_t * tls = malloc(sizeof(*tls));
    if (!tls) return NULL;

    tls->error = 0;
    tls->_ssl = NULL;

    return tls;
}


error_t
reset_tls(tls_t * tls, int client_fd)
{
    dev_error(tls == NULL);

    tls->error = 0;

    ERR_clear_error();

    if (tls->_ssl) {
        SSL_free(tls->_ssl);
        tls->_ssl = NULL;
    }

    tls->_ssl = SSL_new(_tls.ssl_ctx);

    SSL_set_fd(tls->_ssl, client_fd);

    return -1;
}


error_t
accept_tls(tls_t * tls, int client_fd, blob_t * client_digest)
{
    // TODO(jason): this should probably just set the client fd and not reset
    // since reset should happen at the end of a request
    reset_tls(tls, client_fd);
    erase_blob(client_digest);

    int rc = SSL_accept(tls->_ssl);
    if (rc != 1) {
        error_log_tls();
        return -1;
    }

    X509 * client_cert = SSL_get0_peer_certificate(tls->_ssl);
    if (client_cert) {
        if (SSL_get_verify_result(tls->_ssl) != X509_V_OK) {
            error_log_tls();
            return -1;
        }

        unsigned int len = client_digest->capacity;
        if (!X509_digest(client_cert, EVP_sha256(), client_digest->data, &len)) {
            error_log_tls();
            return -1;
        }
        client_digest->size = len;
    }

    return 0;
}


/*
error_t
client_cert_tls(tls_t * tls)
{
    X509 * peer = NULL;
    if (peer = SSL_get0_peer_certificate(tls->_ssl)) {
        if (SSL_get_verify_result(tls->_ssl) == X509_V_OK) {
            // The client sent a certificate which verified OK
            return 0;
        }
    }

    return -1;
}
*/


void
free_tls(tls_t * tls)
{
    SSL_free(tls->_ssl);
    free(tls);
}


error_t
shutdown_tls(tls_t * tls)
{
    SSL_shutdown(tls->_ssl);
    SSL_free(tls->_ssl);
    tls->_ssl = NULL;

    return 0;
}


ssize_t
write_tls(tls_t * tls, const blob_t * buf)
{
    // TODO(jason): revisit return values
    return SSL_write(tls->_ssl, buf->data, buf->size);
}


ssize_t
read_tls(tls_t * tls, blob_t * blob)
{
    SSL * ssl = tls->_ssl;

    size_t available = available_blob(blob);
    u8 * buf = &blob->data[blob->size];

    int rc = SSL_read(ssl, buf, available);
    if (rc > 0) {
        blob->size += rc;
        return rc;
    }
    else {
        error_log_tls();
        // TODO(jason): probably wrong, but i'm tired of looking into openssl error handling
        return rc < 0 ? -1 : 0;
    }
}


//ssize_t
//send_file_tls(tls_t * tls, int fd, size_t len)
//{
//    ssize_t written = SSL_sendfile(tls->_ssl, fd, 0, len, 0);
//    if (written < 0) {
//        error_log_tls();
//        return -1;
//    }
//    else {
//        return written;
//    }
//}

