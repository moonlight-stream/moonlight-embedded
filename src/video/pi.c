/*
Copyright (c) 2012, Broadcom Europe Ltd
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:
  * Redistributions of source code must retain the above copyright
  notice, this list of conditions and the following disclaimer.
  * Redistributions in binary form must reproduce the above copyright
  notice, this list of conditions and the following disclaimer in the
  documentation and/or other materials provided with the distribution.
  * Neither the name of the copyright holder nor the
  names of its contributors may be used to endorse or promote products
  derived from this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY
DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND
ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*/

// Video decode on Raspberry Pi using OpenMAX IL though the ilcient helper library
// Based upon video decode example from the Raspberry Pi firmware

#include "video.h"

#include <Limelight.h>

#include <sps_patcher.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ilclient.h>
#include <bcm_host.h>

static TUNNEL_T tunnel[2];
static COMPONENT_T *list[3];
static ILCLIENT_T *client;

static COMPONENT_T *video_decode = NULL, *video_render = NULL;

static int port_settings_changed;
static int first_packet;
static h264_sps_patch_config_t sps_patch_config;

static int decoder_renderer_setup(int videoFormat, int width, int height, int redrawRate, void* context, int drFlags) {
  if (videoFormat != VIDEO_FORMAT_H264) {
    fprintf(stderr, "Video format not supported\n");
    return -1;
  }

  bcm_host_init();

  memset(&sps_patch_config, 0, sizeof(sps_patch_config));
  // Some decoders rely on H264 level to decide how many buffers are needed.
  // Since we only need one frame buffered, we'll set level as low as we can
  // for known resolution combinations. Otherwise leave the profile alone.
  if (width == 1280 && height == 720)
    sps_patch_config.level_idc = 32; // Max 5 buffered frames at 1280x720x60
  else if (width == 1920 && height == 1080)
    sps_patch_config.level_idc = 42; // Max 4 buffered frames at 1920x1080x60
  sps_patch_config.num_ref_frames = 1;
  sps_patch_config.flags = H264_SPS_PATCH_FLAG_ADD_OR_PATCH_BITSTREAM_RESTRICTIONS |
                           H264_SPS_PATCH_FLAG_LEGACY_BITSTREAM_RESTRICTIONS;

  OMX_VIDEO_PARAM_PORTFORMATTYPE format;

  memset(list, 0, sizeof(list));
  memset(tunnel, 0, sizeof(tunnel));

  if((client = ilclient_init()) == NULL) {
    fprintf(stderr, "Can't initialize video\n");
    return -2;
  }

  if(OMX_Init() != OMX_ErrorNone) {
    fprintf(stderr, "Can't initialize OMX\n");
    return -2;
  }

  // create video_decode
  if(ilclient_create_component(client, &video_decode, "video_decode", ILCLIENT_DISABLE_ALL_PORTS | ILCLIENT_ENABLE_INPUT_BUFFERS) != 0){
    fprintf(stderr, "Can't create video decode\n");
    return -2;
  }

  list[0] = video_decode;

  // create video_render
  if(ilclient_create_component(client, &video_render, "video_render", ILCLIENT_DISABLE_ALL_PORTS) != 0){
    fprintf(stderr, "Can't create video renderer\n");
    return -2;
  }

  list[1] = video_render;

  set_tunnel(tunnel, video_decode, 131, video_render, 90);

  ilclient_change_component_state(video_decode, OMX_StateIdle);

  memset(&format, 0, sizeof(OMX_VIDEO_PARAM_PORTFORMATTYPE));
  format.nSize = sizeof(OMX_VIDEO_PARAM_PORTFORMATTYPE);
  format.nVersion.nVersion = OMX_VERSION;
  format.nPortIndex = 130;
  format.eCompressionFormat = OMX_VIDEO_CodingAVC;

  OMX_PARAM_DATAUNITTYPE unit;

  memset(&unit, 0, sizeof(OMX_PARAM_DATAUNITTYPE));
  unit.nSize = sizeof(OMX_PARAM_DATAUNITTYPE);
  unit.nVersion.nVersion = OMX_VERSION;
  unit.nPortIndex = 130;
  unit.eUnitType = OMX_DataUnitCodedPicture;
  unit.eEncapsulationType = OMX_DataEncapsulationElementaryStream;

  if(OMX_SetParameter(ILC_GET_HANDLE(video_decode), OMX_IndexParamVideoPortFormat, &format) != OMX_ErrorNone ||
     OMX_SetParameter(ILC_GET_HANDLE(video_decode), OMX_IndexParamBrcmDataUnit, &unit) != OMX_ErrorNone) {
    fprintf(stderr, "Failed to set video parameters\n");
    return -2;
  }

  OMX_CONFIG_LATENCYTARGETTYPE latencyTarget;
  memset(&latencyTarget, 0, sizeof(OMX_CONFIG_LATENCYTARGETTYPE));
  latencyTarget.nSize = sizeof(OMX_PARAM_PORTDEFINITIONTYPE);
  latencyTarget.nVersion.nVersion = OMX_VERSION;
  latencyTarget.nPortIndex = 90;
  latencyTarget.bEnabled = OMX_TRUE;
  latencyTarget.nFilter = 2;
  latencyTarget.nTarget = 4000;
  latencyTarget.nShift = 3;
  latencyTarget.nSpeedFactor = -135;
  latencyTarget.nInterFactor = 500;
  latencyTarget.nAdjCap = 20;

  if(OMX_SetParameter(ILC_GET_HANDLE(video_render), OMX_IndexConfigLatencyTarget, &latencyTarget) != OMX_ErrorNone) {
    fprintf(stderr, "Failed to set video render parameters\n");
    exit(EXIT_FAILURE);
  }

  OMX_CONFIG_ROTATIONTYPE rotationType;
  memset(&rotationType, 0, sizeof(OMX_CONFIG_ROTATIONTYPE));
  rotationType.nSize = sizeof(OMX_CONFIG_ROTATIONTYPE);
  rotationType.nVersion.nVersion = OMX_VERSION;
  rotationType.nPortIndex = 90;
  int displayRotation = drFlags & DISPLAY_ROTATE_MASK;
  switch (displayRotation) {
  case DISPLAY_ROTATE_90:
    rotationType.nRotation = 90;
    break;
  case DISPLAY_ROTATE_180:
    rotationType.nRotation = 180;
    break;
  case DISPLAY_ROTATE_270:
    rotationType.nRotation = 270;
    break;
  }

  if(OMX_SetParameter(ILC_GET_HANDLE(video_render), OMX_IndexConfigCommonRotate, &rotationType) != OMX_ErrorNone) {
    fprintf(stderr, "Failed to set video rotation\n");
    exit(EXIT_FAILURE);
  }

  OMX_PARAM_PORTDEFINITIONTYPE port;

  memset(&port, 0, sizeof(OMX_PARAM_PORTDEFINITIONTYPE));
  port.nSize = sizeof(OMX_PARAM_PORTDEFINITIONTYPE);
  port.nVersion.nVersion = OMX_VERSION;
  port.nPortIndex = 130;
  if(OMX_GetParameter(ILC_GET_HANDLE(video_decode), OMX_IndexParamPortDefinition, &port) != OMX_ErrorNone) {
    fprintf(stderr, "Failed to get decoder port definition\n");
    return -2;
  }

  // Increase the buffer size to fit the largest possible frame
  port.nBufferSize = INITIAL_DECODER_BUFFER_SIZE;

  if(OMX_SetParameter(ILC_GET_HANDLE(video_decode), OMX_IndexParamPortDefinition, &port) == OMX_ErrorNone &&
     ilclient_enable_port_buffers(video_decode, 130, NULL, NULL, NULL) == 0) {

    port_settings_changed = 0;
    first_packet = 1;

    ilclient_change_component_state(video_decode, OMX_StateExecuting);
  } else {
    fprintf(stderr, "Can't setup video\n");
    return -2;
  }

  return 0;
}

static void decoder_renderer_cleanup() {
  OMX_BUFFERHEADERTYPE *buf;
  if((buf = ilclient_get_input_buffer(video_decode, 130, 1)) == NULL){
    fprintf(stderr, "Can't get video buffer\n");
    exit(EXIT_FAILURE);
  }

  buf->nFilledLen = 0;
  buf->nFlags = OMX_BUFFERFLAG_TIME_UNKNOWN | OMX_BUFFERFLAG_EOS;

  if(OMX_EmptyThisBuffer(ILC_GET_HANDLE(list[0]), buf) != OMX_ErrorNone){
    fprintf(stderr, "Can't empty video buffer\n");
    return;
  }

  // need to flush the renderer to allow video_decode to disable its input port
  ilclient_flush_tunnels(tunnel, 0);

  ilclient_disable_port_buffers(list[0], 130, NULL, NULL, NULL);

  ilclient_disable_tunnel(tunnel);
  ilclient_teardown_tunnels(tunnel);

  ilclient_state_transition(list, OMX_StateIdle);
  ilclient_state_transition(list, OMX_StateLoaded);

  ilclient_cleanup_components(list);

  OMX_Deinit();

  ilclient_destroy(client);
}

static int decoder_renderer_submit_decode_unit(PDECODE_UNIT decodeUnit) {
  OMX_BUFFERHEADERTYPE *buf = NULL;

  PLENTRY entry = decodeUnit->bufferList;
  while (entry != NULL) {
    if (buf == NULL) {
      if ((buf = ilclient_get_input_buffer(video_decode, 130, 1)) == NULL) {
        fprintf(stderr, "Can't get video buffer\n");
        exit(EXIT_FAILURE);
      }
      buf->nFilledLen = 0;
      buf->nOffset = 0;
      buf->nFlags = OMX_BUFFERFLAG_ENDOFFRAME | OMX_BUFFERFLAG_EOS;
      if(first_packet) {
        buf->nFlags = OMX_BUFFERFLAG_STARTTIME;
        first_packet = 0;
      }
    }

    uint8_t* patched_sps = NULL;
    const uint8_t* src_data = (const uint8_t*)entry->data;
    size_t src_len = (size_t)entry->length;

    if (entry->bufferType == BUFFER_TYPE_SPS) {
      size_t patched_len = 0;
      if (h264_sps_patch(src_data, src_len, &sps_patch_config, &patched_sps, &patched_len) == H264_SPS_PATCH_OK) {
        src_data = patched_sps;
        src_len = patched_len;
      }
    }

    if (src_len > buf->nAllocLen - buf->nFilledLen) {
      h264_sps_patch_free(patched_sps);
      fprintf(stderr, "Video decoder buffer too small\n");
      buf->nFilledLen = 0;
      OMX_EmptyThisBuffer(ILC_GET_HANDLE(video_decode), buf);
      return DR_NEED_IDR;
    }
    memcpy(buf->pBuffer + buf->nFilledLen, src_data, src_len);
    buf->nFilledLen += (uint32_t)src_len;
    h264_sps_patch_free(patched_sps);

    if (entry->bufferType != BUFFER_TYPE_PICDATA || entry->next == NULL || entry->next->bufferType != BUFFER_TYPE_PICDATA) {
      if(port_settings_changed == 0 && ((buf->nFilledLen > 0 && ilclient_remove_event(video_decode, OMX_EventPortSettingsChanged, 131, 0, 0, 1) == 0) || (buf->nFilledLen == 0 && ilclient_wait_for_event(video_decode, OMX_EventPortSettingsChanged, 131, 0, 0, 1, ILCLIENT_EVENT_ERROR | ILCLIENT_PARAMETER_CHANGED, 10000) == 0))) {
        port_settings_changed = 1;

        if(ilclient_setup_tunnel(tunnel, 0, 0) != 0) {
          fprintf(stderr, "Can't setup video\n");
          exit(EXIT_FAILURE);
        }

        ilclient_change_component_state(video_render, OMX_StateExecuting);
      }

      if(OMX_EmptyThisBuffer(ILC_GET_HANDLE(video_decode), buf) != OMX_ErrorNone){
        fprintf(stderr, "Can't empty video buffer\n");
        exit(EXIT_FAILURE);
      }
      buf = NULL;
    }

    entry = entry->next;
  }

  return DR_OK;
}

DECODER_RENDERER_CALLBACKS decoder_callbacks_pi = {
  .setup = decoder_renderer_setup,
  .cleanup = decoder_renderer_cleanup,
  .submitDecodeUnit = decoder_renderer_submit_decode_unit,
  .capabilities = CAPABILITY_DIRECT_SUBMIT,
};
