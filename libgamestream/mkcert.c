/*
 * Moonlight is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 *
 * Moonlight is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with Moonlight; if not, see <http://www.gnu.org/licenses/>.
 */

#include "mkcert.h"

#include <stdio.h>
#include <stdlib.h>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>

static const int NUM_BITS = 2048;
static const int SERIAL = 0;
static const int NUM_YEARS = 10;

static int mkcert(X509 **x509p, EVP_PKEY **pkeyp, int bits, int serial, int years);

CERT_KEY_PAIR mkcert_generate() {
    X509 *x509 = NULL;
    EVP_PKEY *pkey = NULL;

    if (!mkcert(&x509, &pkey, NUM_BITS, SERIAL, NUM_YEARS)) {
        return (CERT_KEY_PAIR) {NULL, NULL};
    }

    return (CERT_KEY_PAIR) {x509, pkey};
}

void mkcert_free(CERT_KEY_PAIR certKeyPair) {
    X509_free(certKeyPair.x509);
    EVP_PKEY_free(certKeyPair.pkey);
}

int mkcert_save(const char* certFile, const char* keyPairFile, CERT_KEY_PAIR certKeyPair) {
    if (certKeyPair.x509 == NULL || certKeyPair.pkey == NULL) {
        return -1;
    }

    FILE* certFilePtr = fopen(certFile, "w");
    if (certFilePtr == NULL) {
        return -1;
    }

    FILE* keyPairFilePtr = fopen(keyPairFile, "w");
    if (keyPairFilePtr == NULL) {
        fclose(certFilePtr);
        return -1;
    }

    int ret = 0;
    if (PEM_write_PrivateKey(keyPairFilePtr, certKeyPair.pkey, NULL, NULL, 0, NULL, NULL) != 1 ||
        PEM_write_X509(certFilePtr, certKeyPair.x509) != 1) {
        ret = -1;
    }

    fclose(certFilePtr);
    fclose(keyPairFilePtr);

    return ret;
}

static int mkcert(X509 **x509p, EVP_PKEY **pkeyp, int bits, int serial, int years) {
    EVP_PKEY_CTX* ctx = NULL;
    EVP_PKEY* pk = NULL;
    X509* cert = NULL;
    X509_NAME* name = NULL;

    ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, NULL);
    if (ctx == NULL ||
        EVP_PKEY_keygen_init(ctx) <= 0 ||
        EVP_PKEY_CTX_set_rsa_keygen_bits(ctx, bits) <= 0 ||
        EVP_PKEY_keygen(ctx, &pk) <= 0) {
        goto err;
    }

    EVP_PKEY_CTX_free(ctx);
    ctx = NULL;

    cert = X509_new();
    if (cert == NULL ||
        X509_set_version(cert, 2) != 1 ||
        ASN1_INTEGER_set(X509_get_serialNumber(cert), serial) != 1) {
        goto err;
    }

    if (X509_gmtime_adj(X509_getm_notBefore(cert), 0) == NULL ||
        X509_gmtime_adj(X509_getm_notAfter(cert), 60L * 60 * 24 * 365 * years) == NULL ||
        X509_set_pubkey(cert, pk) != 1) {
        goto err;
    }

    name = X509_NAME_new();
    if (name == NULL ||
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (unsigned char*)"NVIDIA GameStream Client", -1, -1, 0) != 1 ||
        X509_set_subject_name(cert, name) != 1 ||
        X509_set_issuer_name(cert, name) != 1) {
        goto err;
    }
    X509_NAME_free(name);
    name = NULL;

    if (!X509_sign(cert, pk, EVP_sha256())) {
        goto err;
    }

    *x509p = cert;
    *pkeyp = pk;

    return 1;
err:
    EVP_PKEY_CTX_free(ctx);
    X509_NAME_free(name);
    X509_free(cert);
    EVP_PKEY_free(pk);
    return 0;
}
