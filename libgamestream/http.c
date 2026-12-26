/*
 * This file is part of Moonlight Embedded.
 *
 * Copyright (C) 2015 Iwan Timmer
 *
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

#include "http.h"
#include "errors.h"

#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <curl/curl.h>
#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>

#define HTTP_MAX_RESPONSE_SIZE (16 * 1024 * 1024)
#define HTTP_CONNECT_TIMEOUT_MS 5000L
#define HTTP_DEFAULT_TIMEOUT_MS 30000U

static CURL *curl;

static bool debug;

static int compute_pinned_pubkey(const char* certPem, char* out, size_t outSize)
{
  BIO* bio = NULL;
  X509* x509 = NULL;
  unsigned char* spki = NULL;
  unsigned char* p = NULL;
  int spkiLen = 0;
  unsigned char digest[32];
  unsigned int digestLen = 0;
  int ret = GS_FAILED;

  if (certPem == NULL || out == NULL || outSize < 53) {
    gs_error = "Invalid pinned certificate buffer";
    return GS_FAILED;
  }

  bio = BIO_new_mem_buf(certPem, -1);
  if (bio == NULL) {
    gs_error = "Out of memory";
    return GS_OUT_OF_MEMORY;
  }

  x509 = PEM_read_bio_X509(bio, NULL, NULL, NULL);
  if (x509 == NULL || X509_get_X509_PUBKEY(x509) == NULL) {
    gs_error = "Failed to parse server certificate";
    goto cleanup;
  }

  spkiLen = i2d_X509_PUBKEY(X509_get_X509_PUBKEY(x509), NULL);
  if (spkiLen <= 0) {
    gs_error = "Failed to encode server public key";
    goto cleanup;
  }

  spki = malloc((size_t)spkiLen);
  if (spki == NULL) {
    gs_error = "Out of memory";
    ret = GS_OUT_OF_MEMORY;
    goto cleanup;
  }

  p = spki;
  if (i2d_X509_PUBKEY(X509_get_X509_PUBKEY(x509), &p) != spkiLen) {
    gs_error = "Failed to encode server public key";
    goto cleanup;
  }

  if (EVP_Digest(spki, (size_t)spkiLen, digest, &digestLen, EVP_sha256(), NULL) != 1 || digestLen != 32) {
    gs_error = "Failed to hash server public key";
    goto cleanup;
  }

  memcpy(out, "sha256//", 8);
  if (EVP_EncodeBlock((unsigned char*)(out + 8), digest, (int)digestLen) != 44) {
    gs_error = "Failed to encode server public key hash";
    goto cleanup;
  }

  ret = GS_OK;

cleanup:
  free(spki);
  X509_free(x509);
  BIO_free(bio);
  return ret;
}

static size_t _write_curl(void *contents, size_t size, size_t nmemb, void *userp)
{
  if (size != 0 && nmemb > SIZE_MAX / size)
    return 0;

  size_t realsize = size * nmemb;
  if (realsize == 0)
    return 0;

  PHTTP_DATA mem = (PHTTP_DATA)userp;
  if (realsize > HTTP_MAX_RESPONSE_SIZE || mem->size > HTTP_MAX_RESPONSE_SIZE - realsize)
    return 0;

  char *new_mem = realloc(mem->memory, mem->size + realsize + 1);
  if (new_mem == NULL)
    return 0;

  mem->memory = new_mem;
  memcpy(&(mem->memory[mem->size]), contents, realsize);
  mem->size += realsize;
  mem->memory[mem->size] = 0;

  return realsize;
}

int http_init(const char* keyDirectory, int logLevel) {
  curl = curl_easy_init();
  debug = logLevel >= 2;
  if (!curl)
    return GS_FAILED;

  char certificateFilePath[4096];
  snprintf(certificateFilePath, sizeof(certificateFilePath), "%s/%s", keyDirectory, CERTIFICATE_FILE_NAME);

  char keyFilePath[4096];
  snprintf(keyFilePath, sizeof(keyFilePath), "%s/%s", keyDirectory, KEY_FILE_NAME);

  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
  curl_easy_setopt(curl, CURLOPT_SSLCERTTYPE,"PEM");
  curl_easy_setopt(curl, CURLOPT_SSLCERT, certificateFilePath);
  curl_easy_setopt(curl, CURLOPT_SSLKEYTYPE, "PEM");
  curl_easy_setopt(curl, CURLOPT_SSLKEY, keyFilePath);
  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, _write_curl);
  curl_easy_setopt(curl, CURLOPT_MAXFILESIZE_LARGE, (curl_off_t)HTTP_MAX_RESPONSE_SIZE);
  curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
  curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 0L);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, HTTP_CONNECT_TIMEOUT_MS);
  curl_easy_setopt(curl, CURLOPT_SSL_SESSIONID_CACHE, 0L);

  return GS_OK;
}

int http_request_ex(const char* url,
                    const uint8_t* postBody,
                    size_t postBodyLength,
                    const char* contentType,
                    uint32_t timeoutMs,
                    const char* pinnedCertPem,
                    PHTTP_DATA data) {
  int ret = GS_OK;
  struct curl_slist* headers = NULL;
  char pinnedPubKey[64];

  if (curl == NULL || url == NULL || data == NULL) {
    gs_error = "Invalid HTTP request";
    return GS_FAILED;
  }

  if (pinnedCertPem != NULL) {
    ret = compute_pinned_pubkey(pinnedCertPem, pinnedPubKey, sizeof(pinnedPubKey));
    if (ret != GS_OK) {
      return ret;
    }

    CURLcode pinRes = curl_easy_setopt(curl, CURLOPT_PINNEDPUBLICKEY, pinnedPubKey);
    if (pinRes != CURLE_OK) {
      gs_error = curl_easy_strerror(pinRes);
      return GS_FAILED;
    }

    curl_easy_setopt(curl, CURLOPT_FRESH_CONNECT, 1L);
    curl_easy_setopt(curl, CURLOPT_FORBID_REUSE, 1L);
  }

  long curlTimeoutMs = LONG_MAX;
#if LONG_MAX >= UINT32_MAX
  curlTimeoutMs = (long)timeoutMs;
#else
  if (timeoutMs <= (uint32_t)LONG_MAX)
    curlTimeoutMs = (long)timeoutMs;
#endif

  curl_easy_setopt(curl, CURLOPT_WRITEDATA, data);
  curl_easy_setopt(curl, CURLOPT_URL, url);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, curlTimeoutMs);
#ifdef __FreeBSD__
  curl_easy_setopt(curl, CURLOPT_FORBID_REUSE, 1L);
#endif

  if (postBody != NULL) {
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, postBody);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)postBodyLength);

    if (contentType != NULL && contentType[0] != '\0') {
      size_t headerLen = strlen("Content-Type: ") + strlen(contentType) + 1;
      char* contentTypeHeader = malloc(headerLen);
      if (contentTypeHeader == NULL) {
        gs_error = "Out of memory";
        ret = GS_OUT_OF_MEMORY;
        goto cleanup;
      }

      snprintf(contentTypeHeader, headerLen, "Content-Type: %s", contentType);
      struct curl_slist* nextHeaders = curl_slist_append(headers, contentTypeHeader);
      free(contentTypeHeader);
      if (nextHeaders == NULL) {
        gs_error = "Out of memory";
        ret = GS_OUT_OF_MEMORY;
        goto cleanup;
      }
      headers = nextHeaders;
    }

    struct curl_slist* nextHeaders = curl_slist_append(headers, "Expect:");
    if (nextHeaders == NULL) {
      gs_error = "Out of memory";
      ret = GS_OUT_OF_MEMORY;
      goto cleanup;
    }
    headers = nextHeaders;

    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  } else {
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, NULL);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)-1);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, NULL);
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
  }

  if (debug)
    printf("Request %s\n", url);

  if (data->size > 0) {
    free(data->memory);
    data->memory = malloc(1);
    if (data->memory == NULL) {
      gs_error = "Out of memory";
      ret = GS_OUT_OF_MEMORY;
      goto cleanup;
    }

    data->memory[0] = 0;
    data->size = 0;
  }

  CURLcode res = curl_easy_perform(curl);

  if (res != CURLE_OK) {
    gs_error = curl_easy_strerror(res);
    ret = GS_FAILED;
    goto cleanup;
  } else if (data->memory == NULL) {
    gs_error = "Out of memory";
    ret = GS_OUT_OF_MEMORY;
    goto cleanup;
  }

  long responseCode = 0;
  CURLcode infoRes = curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &responseCode);
  if (infoRes != CURLE_OK) {
    gs_error = curl_easy_strerror(infoRes);
    ret = GS_FAILED;
    goto cleanup;
  } else if (responseCode >= 300 && responseCode < 400) {
    gs_error = "HTTP redirects are not allowed";
    ret = GS_FAILED;
    goto cleanup;
  } else if (responseCode < 200 || responseCode >= 400) {
    gs_error = "Unexpected HTTP status code";
    ret = GS_FAILED;
    goto cleanup;
  }

  if (debug)
    printf("Response:\n%s\n\n", data->memory);

cleanup:
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, NULL);
  curl_easy_setopt(curl, CURLOPT_POSTFIELDS, NULL);
  curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)-1);
  curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 0L);
  curl_easy_setopt(curl, CURLOPT_PINNEDPUBLICKEY, NULL);
  curl_easy_setopt(curl, CURLOPT_FRESH_CONNECT, 0L);
#ifndef __FreeBSD__
  curl_easy_setopt(curl, CURLOPT_FORBID_REUSE, 0L);
#endif
  if (headers != NULL)
    curl_slist_free_all(headers);

  return ret;
}

int http_request(char* url, PHTTP_DATA data) {
  return http_request_ex(url, NULL, 0, NULL, HTTP_DEFAULT_TIMEOUT_MS, NULL, data);
}

void http_cleanup() {
  curl_easy_cleanup(curl);
}

PHTTP_DATA http_create_data() {
  PHTTP_DATA data = malloc(sizeof(HTTP_DATA));
  if (data == NULL)
    return NULL;

  data->memory = malloc(1);
  if(data->memory == NULL) {
    free(data);
    return NULL;
  }
  data->memory[0] = 0;
  data->size = 0;

  return data;
}

void http_free_data(PHTTP_DATA data) {
  if (data != NULL) {
    if (data->memory != NULL)
      free(data->memory);

    free(data);
  }
}
