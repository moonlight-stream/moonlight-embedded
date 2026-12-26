/*
 * This file is part of Moonlight Embedded.
 *
 * Copyright (C) 2015-2017 Iwan Timmer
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
#include "xml.h"
#include "client.h"
#include "errors.h"
#include "limits.h"

#include <Limelight.h>

#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <uuid/uuid.h>
#include <openssl/rand.h>

#define UNIQUE_FILE_NAME "uniqueid.dat"

#define UNIQUEID_BYTES 8
#define UNIQUEID_CHARS (UNIQUEID_BYTES*2)

static char unique_id[UNIQUEID_CHARS+1];
static char *cert_pem;
static char *key_pem;

const char* gs_error;

#define SIZEOF_AS_HEX_STR(x) (sizeof(x) * 2 + 1)

#define UUID_STRLEN 37

#define HTTP_SHORT_TIMEOUT_MS 10000
#define HTTP_CANCEL_TIMEOUT_MS 30000
#define HTTP_LAUNCH_TIMEOUT_MS 0

static int mkdirtree(const char* directory) {
  char buffer[PATH_MAX];
  char* p = buffer;

  // The passed in string could be a string literal
  // so we must copy it first
  strncpy(p, directory, PATH_MAX - 1);
  buffer[PATH_MAX - 1] = '\0';

  while (*p != 0) {
    // Find the end of the path element
    do {
      p++;
    } while (*p != 0 && *p != '/');

    char oldChar = *p;
    *p = 0;

    // Create the directory if it doesn't exist already
    if (mkdir(buffer, 0775) == -1 && errno != EEXIST) {
        return -1;
    }

    *p = oldChar;
  }

  return 0;
}

static int load_unique_id(const char* keyDirectory) {
  char uniqueFilePath[PATH_MAX];
  snprintf(uniqueFilePath, PATH_MAX, "%s/%s", keyDirectory, UNIQUE_FILE_NAME);

  FILE *fd = fopen(uniqueFilePath, "r");
  if (fd == NULL || fread(unique_id, UNIQUEID_CHARS, 1, fd) != 1) {
    snprintf(unique_id,UNIQUEID_CHARS+1,"0123456789ABCDEF");

    if (fd)
      fclose(fd);
    fd = fopen(uniqueFilePath, "w");
    if (fd == NULL)
      return GS_FAILED;

    fwrite(unique_id, UNIQUEID_CHARS, 1, fd);
  }
  fclose(fd);
  unique_id[UNIQUEID_CHARS] = 0;

  return GS_OK;
}

static char* read_file_to_string(FILE* fd) {
  size_t len = 0;
  size_t cap = 4096;
  char* buf = malloc(cap);
  if (buf == NULL)
    return NULL;

  while (true) {
    if (cap - len < 1024) {
      if (cap > SIZE_MAX / 2) {
        free(buf);
        return NULL;
      }
      size_t new_cap = cap * 2;
      char* new_buf = realloc(buf, new_cap);
      if (new_buf == NULL) {
        free(buf);
        return NULL;
      }
      buf = new_buf;
      cap = new_cap;
    }

    size_t n = fread(buf + len, 1, cap - len - 1, fd);
    len += n;
    if (n == 0)
      break;
  }

  if (ferror(fd) || len == 0) {
    free(buf);
    return NULL;
  }

  buf[len] = '\0';
  return buf;
}

static int write_string_to_file(const char* path, const char* data, mode_t mode) {
  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
  if (fd < 0)
    return -1;

  FILE* file = fdopen(fd, "w");
  if (file == NULL) {
    close(fd);
    return -1;
  }

  size_t len = strlen(data);
  bool write_ok = fwrite(data, 1, len, file) == len;
  bool close_ok = fclose(file) == 0;
  return (write_ok && close_ok) ? 0 : -1;
}

static int save_client_keypair(const char* certFile, const char* keyFile, const CLIENT_KEYPAIR* keyPair) {
  if (keyPair == NULL || keyPair->clientCertPem == NULL || keyPair->clientKeyPem == NULL)
    return -1;

  if (write_string_to_file(keyFile, keyPair->clientKeyPem, 0600) != 0) {
    unlink(keyFile);
    return -1;
  }

  if (write_string_to_file(certFile, keyPair->clientCertPem, 0644) != 0) {
    unlink(certFile);
    unlink(keyFile);
    return -1;
  }

  return 0;
}

static PCLIENT_KEYPAIR generate_client_keypair(void) {
  const char* key_algo = getenv("CLIENT_KEY_ALGORITHM");
  const char* key_param = getenv("CLIENT_KEY_PARAMETER");

  if (key_algo != NULL && key_algo[0] != '\0') {
    const CLIENT_KEYPAIR_CONFIG customConfig = {
      .algorithm = key_algo,
      .parameter = key_param,
    };

    PCLIENT_KEYPAIR keyPair = LiGenerateClientKeyPair(&customConfig);
    if (keyPair != NULL && keyPair->clientCertPem != NULL && keyPair->clientKeyPem != NULL) {
      return keyPair;
    }

    LiFreeClientKeyPair(keyPair);
    if (key_param != NULL && key_param[0] != '\0') {
      fprintf(stderr,
              "Failed to generate custom client key for algorithm %s with parameter %s - falling back to default RSA-4096\n",
              key_algo,
              key_param);
    } else {
      fprintf(stderr,
              "Failed to generate custom client key for algorithm %s - falling back to default RSA-4096\n",
              key_algo);
    }
  } else if (key_param != NULL && key_param[0] != '\0') {
    fprintf(stderr, "Ignoring CLIENT_KEY_PARAMETER without CLIENT_KEY_ALGORITHM: %s\n", key_param);
  }

  return LiGenerateClientKeyPair(NULL);
}

static int load_cert(const char* keyDirectory) {
  char certificateFilePath[PATH_MAX];
  snprintf(certificateFilePath, PATH_MAX, "%s/%s", keyDirectory, CERTIFICATE_FILE_NAME);

  char keyFilePath[PATH_MAX];
  snprintf(&keyFilePath[0], PATH_MAX, "%s/%s", keyDirectory, KEY_FILE_NAME);

  free(cert_pem);
  cert_pem = NULL;
  free(key_pem);
  key_pem = NULL;

  FILE *fd = fopen(certificateFilePath, "r");
  if (fd == NULL) {
    printf("Generating certificate...");
    fflush(stdout);

    PCLIENT_KEYPAIR keyPair = generate_client_keypair();
    if (keyPair == NULL || keyPair->clientCertPem == NULL || keyPair->clientKeyPem == NULL) {
      printf("failed\n");
      LiFreeClientKeyPair(keyPair);
      gs_error = "Can't generate certificate";
      return GS_FAILED;
    }
    printf("done\n");

    int save_ret = save_client_keypair(certificateFilePath, keyFilePath, keyPair);
    LiFreeClientKeyPair(keyPair);
    if (save_ret != 0) {
      gs_error = "Can't save certificate";
      return GS_FAILED;
    }
    fd = fopen(certificateFilePath, "r");
  }

  if (fd == NULL) {
    gs_error = "Can't open certificate file";
    return GS_FAILED;
  }

  cert_pem = read_file_to_string(fd);
  fclose(fd);
  if (cert_pem == NULL) {
    gs_error = "Error loading cert into memory";
    return GS_FAILED;
  }

  fd = fopen(keyFilePath, "r");
  if (fd == NULL) {
    free(cert_pem);
    cert_pem = NULL;
    gs_error = "Error loading key into memory";
    return GS_FAILED;
  }

  key_pem = read_file_to_string(fd);
  fclose(fd);
  if (key_pem == NULL) {
    free(cert_pem);
    cert_pem = NULL;
    gs_error = "Error loading key into memory";
    return GS_FAILED;
  }

  return GS_OK;
}

static int load_serverinfo(PSERVER_DATA server, bool https) {
  uuid_t uuid;
  char uuid_str[UUID_STRLEN];
  char url[4096];
  int ret = GS_INVALID;
  char *pairedText = NULL;
  char *currentGameText = NULL;
  char *stateText = NULL;
  char *serverCodecModeSupportText = NULL;
  char *httpsPortText = NULL;

  uuid_generate_random(uuid);
  uuid_unparse(uuid, uuid_str);

  snprintf(url, sizeof(url), "%s://%s:%d/serverinfo?uniqueid=%s&uuid=%s",
    https ? "https" : "http", server->serverInfo.address, https ? server->httpsPort : server->httpPort, unique_id, uuid_str);

  PHTTP_DATA data = http_create_data();
  if (data == NULL) {
    ret = GS_OUT_OF_MEMORY;
    goto cleanup;
  }
  if (http_request_ex(url, NULL, 0, NULL, HTTP_SHORT_TIMEOUT_MS, NULL, data) != GS_OK) {
    ret = GS_IO_ERROR;
    goto cleanup;
  }

  int status_ret = xml_status(data->memory, data->size);
  if (status_ret != GS_OK) {
    ret = status_ret;
    goto cleanup;
  }

  if (xml_search(data->memory, data->size, "currentgame", &currentGameText) != GS_OK) {
    goto cleanup;
  }

  if (xml_search(data->memory, data->size, "PairStatus", &pairedText) != GS_OK)
    goto cleanup;

  if (xml_search(data->memory, data->size, "appversion", (char**) &server->serverInfo.serverInfoAppVersion) != GS_OK)
    goto cleanup;

  if (xml_search(data->memory, data->size, "state", &stateText) != GS_OK)
    goto cleanup;

  if (xml_search(data->memory, data->size, "ServerCodecModeSupport", &serverCodecModeSupportText) != GS_OK)
    goto cleanup;

  if (xml_search(data->memory, data->size, "gputype", &server->gpuType) != GS_OK)
    goto cleanup;

  if (xml_search(data->memory, data->size, "GsVersion", &server->gsVersion) != GS_OK)
    goto cleanup;

  if (xml_search(data->memory, data->size, "GfeVersion", (char**) &server->serverInfo.serverInfoGfeVersion) != GS_OK)
    goto cleanup;

  if (xml_search(data->memory, data->size, "HttpsPort", &httpsPortText) != GS_OK)
    goto cleanup;

  if (xml_modelist(data->memory, data->size, &server->modes) != GS_OK)
    goto cleanup;

  // These fields are present on all version of GFE that this client supports
  if (!strlen(currentGameText) || !strlen(pairedText) || !strlen(server->serverInfo.serverInfoAppVersion) || !strlen(stateText))
    goto cleanup;

  server->paired = pairedText != NULL && strcmp(pairedText, "1") == 0;
  server->currentGame = currentGameText == NULL ? 0 : atoi(currentGameText);
  server->serverInfo.serverCodecModeSupport = serverCodecModeSupportText == NULL ? SCM_H264 : atoi(serverCodecModeSupportText);
  server->serverMajorVersion = atoi(server->serverInfo.serverInfoAppVersion);
  server->isNvidiaSoftware = strstr(stateText, "MJOLNIR") != NULL;

  server->httpsPort = 47984;
  if (httpsPortText != NULL) {
    errno = 0;
    char* endptr = NULL;
    long parsed_port = strtol(httpsPortText, &endptr, 10);
    if (errno == 0 && endptr != httpsPortText && *endptr == '\0' && parsed_port > 0 && parsed_port <= 65535)
      server->httpsPort = (unsigned short)parsed_port;
  }

  if (strstr(stateText, "_SERVER_BUSY") == NULL) {
    // After GFE 2.8, current game remains set even after streaming
    // has ended. We emulate the old behavior by forcing it to zero
    // if streaming is not active.
    server->currentGame = 0;
  }
  ret = GS_OK;

  cleanup:
  if (data != NULL)
    http_free_data(data);

  if (pairedText != NULL)
    free(pairedText);

  if (currentGameText != NULL)
    free(currentGameText);

  if (stateText != NULL)
    free(stateText);

  if (serverCodecModeSupportText != NULL)
    free(serverCodecModeSupportText);

  if (httpsPortText != NULL)
    free(httpsPortText);

  return ret;
}

static int load_server_status(PSERVER_DATA server) {
  int ret;
  int i;

  /* Fetch the HTTPS port if we don't have one yet */
  if (!server->httpsPort) {
    ret = load_serverinfo(server, false);
    if (ret != GS_OK)
      return ret;
  }

  // Modern GFE versions don't allow serverinfo to be fetched over HTTPS if the client
  // is not already paired. Since we can't pair without knowing the server version, we
  // make another request over HTTP if the HTTPS request fails. We can't just use HTTP
  // for everything because it doesn't accurately tell us if we're paired.
  ret = GS_INVALID;
  for (i = 0; i < 2 && ret != GS_OK; i++) {
    ret = load_serverinfo(server, i == 0);
  }

  if (ret == GS_OK && !server->unsupported) {
    if (server->serverMajorVersion > MAX_SUPPORTED_GFE_VERSION) {
      gs_error = "Ensure you're running the latest version of Moonlight Embedded or downgrade GeForce Experience and try again";
      ret = GS_UNSUPPORTED_VERSION;
    } else if (server->serverMajorVersion < MIN_SUPPORTED_GFE_VERSION) {
      gs_error = "Moonlight Embedded requires a newer version of GeForce Experience. Please upgrade GFE on your PC and try again.";
      ret = GS_UNSUPPORTED_VERSION;
    }
  }

  return ret;
}

static void bytes_to_hex(unsigned char *in, char *out, size_t len) {
  for (int i = 0; i < len; i++) {
    sprintf(out + i * 2, "%02x", in[i]);
  }
  out[len * 2] = 0;
}

static char* build_pairing_url(PSERVER_DATA server, const HTTP_REQUEST_DATA* req) {
  const char* scheme = req->useHttps ? "https" : "http";
  unsigned short port = req->useHttps ? (server->httpsPort ? server->httpsPort : 47984) : server->httpPort;
  const char* path = req->path != NULL ? req->path : "";
  bool hasQuery = req->query != NULL && req->query[0] != '\0';
  const char* querySep = hasQuery ? "?" : "";
  const char* query = hasQuery ? req->query : "";

  int len = snprintf(NULL, 0, "%s://%s:%u%s%s%s",
                     scheme, server->serverInfo.address, port, path, querySep, query);
  if (len < 0)
    return NULL;

  char* url = malloc((size_t)len + 1);
  if (url == NULL)
    return NULL;

  snprintf(url, (size_t)len + 1, "%s://%s:%u%s%s%s",
           scheme, server->serverInfo.address, port, path, querySep, query);
  return url;
}

int gs_unpair(PSERVER_DATA server) {
  int ret = GS_OK;
  char url[4096];
  uuid_t uuid;
  char uuid_str[UUID_STRLEN];
  PHTTP_DATA data = http_create_data();
  if (data == NULL)
    return GS_OUT_OF_MEMORY;

  uuid_generate_random(uuid);
  uuid_unparse(uuid, uuid_str);
  snprintf(url, sizeof(url), "http://%s:%u/unpair?uniqueid=%s&uuid=%s", server->serverInfo.address, server->httpPort, unique_id, uuid_str);
  ret = http_request_ex(url, NULL, 0, NULL, HTTP_SHORT_TIMEOUT_MS, NULL, data);

  http_free_data(data);
  return ret;
}

int gs_pair(PSERVER_DATA server, char* pin) {
  if (server->paired) {
    gs_error = "Already paired";
    return GS_WRONG_STATE;
  }

  int ret = GS_FAILED;
  int status = LI_PS_FAILED;
  char* unverified_cert_pem = NULL;
  const char* transport_error = NULL;
  PPAIRING_CONTEXT ctx = NULL;
  PHTTP_DATA data = NULL;

  PAIRING_CONFIG config = { 0 };
  config.pin = pin;
  config.clientCertPem = cert_pem;
  config.clientKeyPem = key_pem;
  config.uniqueId = server->isNvidiaSoftware ? NULL : unique_id;
  config.appVersion = server->serverInfo.serverInfoAppVersion;

  ctx = LiAllocatePairingContext(&config);
  if (ctx == NULL) {
    gs_error = "Failed to initialize pairing";
    ret = GS_FAILED;
    goto cleanup;
  }

  data = http_create_data();
  if (data == NULL) {
    gs_error = "Out of memory";
    ret = GS_OUT_OF_MEMORY;
    goto cleanup;
  }

  const uint8_t* prev_body = NULL;
  size_t prev_body_len = 0;

  while (true) {
    PHTTP_REQUEST_DATA req = NULL;
    status = LiNextPairingStep(ctx, &req, prev_body, prev_body_len);
    if (status != LI_PS_SEND_REQ || req == NULL)
      break;

    prev_body = NULL;
    prev_body_len = 0;

    if (req->unverifiedCertPem != NULL) {
      char* cert_copy = strdup(req->unverifiedCertPem);
      if (cert_copy == NULL) {
        if (transport_error == NULL)
          transport_error = "Out of memory";
        LiFreeHttpRequestData(req);
        continue;
      }
      free(unverified_cert_pem);
      unverified_cert_pem = cert_copy;
    }

    char* url = build_pairing_url(server, req);
    if (url == NULL) {
      if (transport_error == NULL)
        transport_error = "Out of memory";
      LiFreeHttpRequestData(req);
      continue;
    }

    int http_ret = http_request_ex(url,
                                   req->postBody,
                                   req->postBodyLength,
                                   req->contentType,
                                   req->timeoutMs,
                                   req->useHttps ? unverified_cert_pem : NULL,
                                   data);
    free(url);
    LiFreeHttpRequestData(req);

    if (http_ret != GS_OK) {
      if (transport_error == NULL)
        transport_error = gs_error;
      continue;
    }

    prev_body = (const uint8_t*)data->memory;
    prev_body_len = data->size;
  }

  switch (status) {
    case LI_PS_OK:
      server->paired = true;
      ret = GS_OK;
      break;
    case LI_PS_INCORRECT_PIN:
      gs_error = "Incorrect PIN";
      ret = GS_FAILED;
      break;
    case LI_PS_ALREADY_IN_PROGRESS:
      gs_error = "Another device is already pairing";
      ret = GS_FAILED;
      break;
    case LI_PS_CRYPTO_ERROR:
      gs_error = "Pairing failed due to a cryptographic error";
      ret = GS_FAILED;
      break;
    case LI_PS_INVALID_RESP:
      gs_error = "Invalid response from server";
      ret = GS_INVALID;
      break;
    case LI_PS_MISSING_RESP:
      gs_error = transport_error != NULL ? transport_error : "No response from server";
      ret = GS_FAILED;
      break;
    case LI_PS_SERVER_ERROR:
      gs_error = "Server error";
      ret = GS_FAILED;
      break;
    case LI_PS_FAILED:
    default:
      gs_error = "Pairing failed";
      ret = GS_FAILED;
      break;
  }

cleanup:
  free(unverified_cert_pem);
  http_free_data(data);
  LiFreePairingContext(ctx);

  // If we failed when attempting to pair with a game running, that's likely the issue.
  // Sunshine supports pairing with an active session, but GFE does not.
  if (ret != GS_OK && server->isNvidiaSoftware && status == LI_PS_SERVER_ERROR && server->currentGame != 0) {
    gs_error = "The computer is currently in a game. You must close the game before pairing.";
    ret = GS_WRONG_STATE;
  }

  return ret;
}

int gs_applist(PSERVER_DATA server, PAPP_LIST *list) {
  int ret = GS_OK;
  char url[4096];
  uuid_t uuid;
  char uuid_str[UUID_STRLEN];
  PHTTP_DATA data = http_create_data();
  if (data == NULL)
    return GS_OUT_OF_MEMORY;

  uuid_generate_random(uuid);
  uuid_unparse(uuid, uuid_str);
  snprintf(url, sizeof(url), "https://%s:%u/applist?uniqueid=%s&uuid=%s", server->serverInfo.address, server->httpsPort, unique_id, uuid_str);
  if (http_request_ex(url, NULL, 0, NULL, HTTP_SHORT_TIMEOUT_MS, NULL, data) != GS_OK)
    ret = GS_IO_ERROR;
  else if ((ret = xml_status(data->memory, data->size)) == GS_OK &&
           xml_applist(data->memory, data->size, list) != GS_OK)
    ret = GS_INVALID;

  http_free_data(data);
  return ret;
}

int gs_start_app(PSERVER_DATA server, STREAM_CONFIGURATION *config, int appId, bool sops, bool localaudio, int gamepad_mask) {
  int ret = GS_OK;
  uuid_t uuid;
  char* result = NULL;
  char uuid_str[UUID_STRLEN];

  PDISPLAY_MODE mode = server->modes;
  bool correct_mode = false;
  while (mode != NULL) {
    if (mode->width == config->width && mode->height == config->height) {
      if (mode->refresh == config->fps)
        correct_mode = true;
    }

    mode = mode->next;
  }

  if (!correct_mode && !server->unsupported)
    return GS_NOT_SUPPORTED_MODE;

  RAND_bytes(config->remoteInputAesKey, sizeof(config->remoteInputAesKey));
  memset(config->remoteInputAesIv, 0, sizeof(config->remoteInputAesIv));

  char url[4096];
  u_int32_t rikeyid = 0;
  RAND_bytes(config->remoteInputAesIv, sizeof(rikeyid));
  memcpy(&rikeyid, config->remoteInputAesIv, sizeof(rikeyid));
  rikeyid = htonl(rikeyid);
  char rikey_hex[SIZEOF_AS_HEX_STR(config->remoteInputAesKey)];
  bytes_to_hex(config->remoteInputAesKey, rikey_hex, sizeof(config->remoteInputAesKey));

  PHTTP_DATA data = http_create_data();
  if (data == NULL)
    return GS_OUT_OF_MEMORY;

  // Using an FPS value over 60 causes SOPS to default to 720p60,
  // so force it to 0 to ensure the correct resolution is set. We
  // used to use 60 here but that locked the frame rate to 60 FPS
  // on GFE 3.20.3.
  int fps = (server->isNvidiaSoftware && config->fps > 60) ? 0 : config->fps;

  uuid_generate_random(uuid);
  uuid_unparse(uuid, uuid_str);
  int surround_info = SURROUNDAUDIOINFO_FROM_AUDIO_CONFIGURATION(config->audioConfiguration);
  snprintf(url, sizeof(url), "https://%s:%u/%s?uniqueid=%s&uuid=%s&appid=%d&mode=%dx%dx%d&additionalStates=1&sops=%d&rikey=%s&rikeyid=%d&localAudioPlayMode=%d&surroundAudioInfo=%d&remoteControllersBitmap=%d&gcmap=%d%s%s",
           server->serverInfo.address, server->httpsPort, server->currentGame ? "resume" : "launch", unique_id, uuid_str, appId, config->width, config->height, fps, sops, rikey_hex, rikeyid, localaudio, surround_info, gamepad_mask, gamepad_mask,
           (config->supportedVideoFormats & VIDEO_FORMAT_MASK_10BIT) ? "&hdrMode=1&clientHdrCapVersion=0&clientHdrCapSupportedFlagsInUint32=0&clientHdrCapMetaDataId=NV_STATIC_METADATA_TYPE_1&clientHdrCapDisplayData=0x0x0x0x0x0x0x0x0x0x0" : "",
           LiGetLaunchUrlQueryParameters());
  // /launch and /resume may wait on slow game startup or host prep commands,
  // so rely on the 5s connect timeout instead of a request timeout.
  if ((ret = http_request_ex(url, NULL, 0, NULL, HTTP_LAUNCH_TIMEOUT_MS, NULL, data)) == GS_OK)
    server->currentGame = appId;
  else
    goto cleanup;

  if ((ret = xml_status(data->memory, data->size)) != GS_OK)
    goto cleanup;
  else if ((ret = xml_search(data->memory, data->size, "gamesession", &result)) != GS_OK &&
           (ret = xml_search(data->memory, data->size, "resume", &result)) != GS_OK)
    goto cleanup;

  if (!strcmp(result, "0")) {
    ret = GS_FAILED;
    goto cleanup;
  }

  free(result);
  result = NULL;

  if (xml_search(data->memory, data->size, "sessionUrl0", &result) == GS_OK) {
    server->serverInfo.rtspSessionUrl = result;
    result = NULL;
  }

  cleanup:
  if (result != NULL)
    free(result);

  http_free_data(data);
  return ret;
}

int gs_quit_app(PSERVER_DATA server) {
  int ret = GS_OK;
  char url[4096];
  uuid_t uuid;
  char uuid_str[UUID_STRLEN];
  char* result = NULL;
  PHTTP_DATA data = http_create_data();
  if (data == NULL)
    return GS_OUT_OF_MEMORY;

  uuid_generate_random(uuid);
  uuid_unparse(uuid, uuid_str);
  snprintf(url, sizeof(url), "https://%s:%u/cancel?uniqueid=%s&uuid=%s", server->serverInfo.address, server->httpsPort, unique_id, uuid_str);
  if ((ret = http_request_ex(url, NULL, 0, NULL, HTTP_CANCEL_TIMEOUT_MS, NULL, data)) != GS_OK)
    goto cleanup;

  if ((ret = xml_status(data->memory, data->size)) != GS_OK)
    goto cleanup;
  else if ((ret = xml_search(data->memory, data->size, "cancel", &result)) != GS_OK)
    goto cleanup;

  if (strcmp(result, "0") == 0) {
    ret = GS_FAILED;
    goto cleanup;
  }

  cleanup:
  if (result != NULL)
    free(result);

  http_free_data(data);
  return ret;
}

int gs_init(PSERVER_DATA server, char *address, unsigned short httpPort, const char *keyDirectory, int log_level, bool unsupported) {
  mkdirtree(keyDirectory);
  if (load_unique_id(keyDirectory) != GS_OK)
    return GS_FAILED;

  if (load_cert(keyDirectory))
    return GS_FAILED;

  http_init(keyDirectory, log_level);

  LiInitializeServerInformation(&server->serverInfo);
  server->serverInfo.address = address;
  server->unsupported = unsupported;
  server->httpPort = httpPort ? httpPort : 47989;
  server->httpsPort = 0; /* Populated by load_server_status() */
  return load_server_status(server);
}
