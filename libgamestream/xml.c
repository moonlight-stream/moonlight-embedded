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

#include "xml.h"
#include "errors.h"

#include <errno.h>
#include <expat.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#define STATUS_OK 200
#define XML_MAX_DOCUMENT_SIZE (16 * 1024 * 1024)
#define XML_MAX_ELEMENT_SIZE (1 * 1024 * 1024)
#define XML_MAX_LIST_ITEMS 65536

static char xml_status_error[256];

struct xml_query {
  XML_Parser parser;
  char *memory;
  size_t size;
  int start;
  int depth;
  int target_depth;
  int item_depth;
  size_t item_count;
  int error;
  void* data;
};

struct xml_status_query {
  XML_Parser parser;
  int status;
  int error;
  char status_message[sizeof(xml_status_error)];
};

static void free_applist(PAPP_LIST list) {
  while (list != NULL) {
    PAPP_LIST next = list->next;
    free(list->name);
    free(list);
    list = next;
  }
}

static void free_modelist(PDISPLAY_MODE list) {
  while (list != NULL) {
    PDISPLAY_MODE next = list->next;
    free(list);
    list = next;
  }
}

static unsigned int parse_uint_field(const char *str) {
  if (str == NULL)
    return 0;

  const char *p = str;
  while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
    p++;

  if (*p < '0' || *p > '9')
    return 0;

  errno = 0;
  char *endptr = NULL;
  unsigned long val = strtoul(p, &endptr, 10);
  if (errno != 0 || endptr == p || *endptr != '\0' || val > UINT_MAX)
    return 0;

  return (unsigned int)val;
}

static void XMLCALL _xml_entity_decl(void *userData, const XML_Char *entityName, int is_parameter_entity,
                                     const XML_Char *value, int value_length, const XML_Char *base,
                                     const XML_Char *systemId, const XML_Char *publicId, const XML_Char *notationName) {
  struct xml_query *search = (struct xml_query*) userData;
  search->error = GS_INVALID;
  XML_StopParser(search->parser, XML_FALSE);
}

static void XMLCALL _xml_status_entity_decl(void *userData, const XML_Char *entityName, int is_parameter_entity,
                                            const XML_Char *value, int value_length, const XML_Char *base,
                                            const XML_Char *systemId, const XML_Char *publicId, const XML_Char *notationName) {
  struct xml_status_query *q = (struct xml_status_query*) userData;
  q->error = GS_INVALID;
  XML_StopParser(q->parser, XML_FALSE);
}

static void XMLCALL _xml_start_element(void *userData, const char *name, const char **atts) {
  struct xml_query *search = (struct xml_query*) userData;
  if (strcmp(search->data, name) == 0)
    search->start++;
}

static void XMLCALL _xml_end_element(void *userData, const char *name) {
  struct xml_query *search = (struct xml_query*) userData;
  if (strcmp(search->data, name) == 0)
    search->start--;
}

static void XMLCALL _xml_start_applist_element(void *userData, const char *name, const char **atts) {
  struct xml_query *search = (struct xml_query*) userData;
  search->depth++;
  if (search->error != GS_OK)
    return;

  if (strcmp("App", name) == 0 && search->item_depth == 0) {
    if (search->item_count >= XML_MAX_LIST_ITEMS) {
      search->error = GS_INVALID;
      XML_StopParser(search->parser, XML_FALSE);
      return;
    }

    PAPP_LIST app = calloc(1, sizeof(APP_LIST));
    if (app == NULL) {
      search->error = GS_OUT_OF_MEMORY;
      XML_StopParser(search->parser, XML_FALSE);
      return;
    }

    app->next = (PAPP_LIST) search->data;
    search->data = app;
    search->item_depth = search->depth;
    search->item_count++;
  } else if (search->item_depth > 0 && search->depth == search->item_depth + 1 &&
             search->target_depth == 0 &&
             (strcmp("ID", name) == 0 || strcmp("AppTitle", name) == 0)) {
    search->memory = calloc(1, 1);
    if (search->memory == NULL) {
      search->error = GS_OUT_OF_MEMORY;
      XML_StopParser(search->parser, XML_FALSE);
      return;
    }
    search->size = 0;
    search->start = 1;
    search->target_depth = search->depth;
  }
}

static void XMLCALL _xml_end_applist_element(void *userData, const char *name) {
  struct xml_query *search = (struct xml_query*) userData;
  if (search->error != GS_OK) {
    search->depth--;
    return;
  }

  PAPP_LIST list = (PAPP_LIST) search->data;
  if (search->target_depth > 0 && search->depth == search->target_depth) {
    if (list != NULL && search->memory != NULL) {
      if (strcmp("ID", name) == 0) {
        list->id = atoi(search->memory);
        free(search->memory);
      } else if (strcmp("AppTitle", name) == 0) {
        free(list->name);
        list->name = search->memory;
      } else {
        free(search->memory);
      }
    } else {
      free(search->memory);
    }
    search->memory = NULL;
    search->size = 0;
    search->start = 0;
    search->target_depth = 0;
  } else if (search->item_depth > 0 && search->depth == search->item_depth) {
    if (list != NULL && list->name == NULL) {
      search->data = list->next;
      free(list);
    }
    search->item_depth = 0;
  }
  search->depth--;
}

static void XMLCALL _xml_start_mode_element(void *userData, const char *name, const char **atts) {
  struct xml_query *search = (struct xml_query*) userData;
  search->depth++;
  if (search->error != GS_OK)
    return;

  if (strcmp("DisplayMode", name) == 0 && search->item_depth == 0) {
    if (search->item_count >= XML_MAX_LIST_ITEMS) {
      search->error = GS_INVALID;
      XML_StopParser(search->parser, XML_FALSE);
      return;
    }

    PDISPLAY_MODE mode = calloc(1, sizeof(DISPLAY_MODE));
    if (mode == NULL) {
      search->error = GS_OUT_OF_MEMORY;
      XML_StopParser(search->parser, XML_FALSE);
      return;
    }
    mode->next = (PDISPLAY_MODE) search->data;
    search->data = mode;
    search->item_depth = search->depth;
    search->item_count++;
  } else if (search->item_depth > 0 && search->depth == search->item_depth + 1 &&
             search->target_depth == 0 &&
             (strcmp("Height", name) == 0 || strcmp("Width", name) == 0 || strcmp("RefreshRate", name) == 0)) {
    search->memory = calloc(1, 1);
    if (search->memory == NULL) {
      search->error = GS_OUT_OF_MEMORY;
      XML_StopParser(search->parser, XML_FALSE);
      return;
    }
    search->size = 0;
    search->start = 1;
    search->target_depth = search->depth;
  }
}

static void XMLCALL _xml_end_mode_element(void *userData, const char *name) {
  struct xml_query *search = (struct xml_query*) userData;
  if (search->error != GS_OK) {
    search->depth--;
    return;
  }

  if (search->target_depth > 0 && search->depth == search->target_depth) {
    PDISPLAY_MODE mode = (PDISPLAY_MODE) search->data;
    if (mode != NULL && search->memory != NULL) {
      if (strcmp("Width", name) == 0)
        mode->width = parse_uint_field(search->memory);
      else if (strcmp("Height", name) == 0)
        mode->height = parse_uint_field(search->memory);
      else if (strcmp("RefreshRate", name) == 0)
        mode->refresh = parse_uint_field(search->memory);
    }

    free(search->memory);
    search->memory = NULL;
    search->size = 0;
    search->start = 0;
    search->target_depth = 0;
  } else if (search->item_depth > 0 && search->depth == search->item_depth) {
    search->item_depth = 0;
  }
  search->depth--;
}

static void XMLCALL _xml_start_status_element(void *userData, const char *name, const char **atts) {
  struct xml_status_query *q = (struct xml_status_query*) userData;
  if (strcmp("root", name) == 0) {
    for (int i = 0; atts[i] && atts[i + 1]; i += 2) {
      if (strcmp("status_code", atts[i]) == 0)
        q->status = atoi(atts[i + 1]);
      else if (strcmp("status_message", atts[i]) == 0)
        snprintf(q->status_message, sizeof(q->status_message), "%s", atts[i + 1]);
    }
  }
}

static void XMLCALL _xml_end_status_element(void *userData, const char *name) { }

static void XMLCALL _xml_write_data(void *userData, const XML_Char *s, int len) {
  struct xml_query *search = (struct xml_query*) userData;
  if (search->error != GS_OK || search->start <= 0 || len <= 0)
    return;

  if (search->target_depth > 0 && search->depth != search->target_depth)
    return;

  if ((size_t)len > XML_MAX_ELEMENT_SIZE || search->size > XML_MAX_ELEMENT_SIZE - (size_t)len) {
    search->error = GS_INVALID;
    XML_StopParser(search->parser, XML_FALSE);
    return;
  }

  char *new_mem = realloc(search->memory, search->size + (size_t)len + 1);
  if (new_mem == NULL) {
    search->error = GS_OUT_OF_MEMORY;
    XML_StopParser(search->parser, XML_FALSE);
    return;
  }

  search->memory = new_mem;
  memcpy(&(search->memory[search->size]), s, (size_t)len);
  search->size += (size_t)len;
  search->memory[search->size] = 0;
}

int xml_search(char* data, size_t len, char* node, char** result) {
  if (data == NULL || node == NULL || result == NULL || len > XML_MAX_DOCUMENT_SIZE) {
    gs_error = "Invalid XML input";
    return GS_INVALID;
  }

  struct xml_query search = {0};
  search.data = node;
  search.error = GS_OK;
  search.memory = calloc(1, 1);
  if (search.memory == NULL) {
    gs_error = "Out of memory";
    return GS_OUT_OF_MEMORY;
  }

  XML_Parser parser = XML_ParserCreate("UTF-8");
  if (parser == NULL) {
    free(search.memory);
    gs_error = "Out of memory";
    return GS_OUT_OF_MEMORY;
  }

  search.parser = parser;
  XML_SetUserData(parser, &search);
  XML_SetEntityDeclHandler(parser, _xml_entity_decl);
  XML_SetElementHandler(parser, _xml_start_element, _xml_end_element);
  XML_SetCharacterDataHandler(parser, _xml_write_data);
  if (!XML_Parse(parser, data, (int)len, 1) || search.error != GS_OK) {
    int ret = search.error != GS_OK ? search.error : GS_INVALID;
    if (ret == GS_OUT_OF_MEMORY)
      gs_error = "Out of memory";
    else if (search.error != GS_OK)
      gs_error = "Invalid XML";
    else
      gs_error = XML_ErrorString(XML_GetErrorCode(parser));
    XML_ParserFree(parser);
    free(search.memory);
    return ret;
  }

  XML_ParserFree(parser);
  *result = search.memory;

  return GS_OK;
}

int xml_applist(char* data, size_t len, PAPP_LIST *app_list) {
  if (data == NULL || app_list == NULL || len > XML_MAX_DOCUMENT_SIZE) {
    gs_error = "Invalid XML input";
    return GS_INVALID;
  }

  struct xml_query query = {0};
  query.error = GS_OK;
  XML_Parser parser = XML_ParserCreate("UTF-8");
  if (parser == NULL) {
    gs_error = "Out of memory";
    return GS_OUT_OF_MEMORY;
  }

  query.parser = parser;
  XML_SetUserData(parser, &query);
  XML_SetEntityDeclHandler(parser, _xml_entity_decl);
  XML_SetElementHandler(parser, _xml_start_applist_element, _xml_end_applist_element);
  XML_SetCharacterDataHandler(parser, _xml_write_data);
  if (!XML_Parse(parser, data, (int)len, 1) || query.error != GS_OK) {
    int ret = query.error != GS_OK ? query.error : GS_INVALID;
    if (ret == GS_OUT_OF_MEMORY)
      gs_error = "Out of memory";
    else if (query.error != GS_OK)
      gs_error = "Invalid XML";
    else
      gs_error = XML_ErrorString(XML_GetErrorCode(parser));
    XML_ParserFree(parser);
    free(query.memory);
    free_applist((PAPP_LIST) query.data);
    return ret;
  }

  XML_ParserFree(parser);
  free(query.memory);
  *app_list = (PAPP_LIST) query.data;

  return GS_OK;
}

int xml_modelist(char* data, size_t len, PDISPLAY_MODE *mode_list) {
  if (data == NULL || mode_list == NULL || len > XML_MAX_DOCUMENT_SIZE) {
    gs_error = "Invalid XML input";
    return GS_INVALID;
  }

  struct xml_query query = {0};
  query.error = GS_OK;
  XML_Parser parser = XML_ParserCreate("UTF-8");
  if (parser == NULL) {
    gs_error = "Out of memory";
    return GS_OUT_OF_MEMORY;
  }

  query.parser = parser;
  XML_SetUserData(parser, &query);
  XML_SetEntityDeclHandler(parser, _xml_entity_decl);
  XML_SetElementHandler(parser, _xml_start_mode_element, _xml_end_mode_element);
  XML_SetCharacterDataHandler(parser, _xml_write_data);
  if (!XML_Parse(parser, data, (int)len, 1) || query.error != GS_OK) {
    int ret = query.error != GS_OK ? query.error : GS_INVALID;
    if (ret == GS_OUT_OF_MEMORY)
      gs_error = "Out of memory";
    else if (query.error != GS_OK)
      gs_error = "Invalid XML";
    else
      gs_error = XML_ErrorString(XML_GetErrorCode(parser));
    XML_ParserFree(parser);
    free(query.memory);
    free_modelist((PDISPLAY_MODE) query.data);
    return ret;
  }

  XML_ParserFree(parser);
  free(query.memory);
  *mode_list = (PDISPLAY_MODE) query.data;

  return GS_OK;
}

int xml_status(char* data, size_t len) {
  if (data == NULL || len > XML_MAX_DOCUMENT_SIZE) {
    gs_error = "Invalid XML input";
    return GS_INVALID;
  }

  struct xml_status_query q = {0};
  q.error = GS_OK;
  XML_Parser parser = XML_ParserCreate("UTF-8");
  if (parser == NULL) {
    gs_error = "Out of memory";
    return GS_OUT_OF_MEMORY;
  }

  q.parser = parser;
  XML_SetUserData(parser, &q);
  XML_SetEntityDeclHandler(parser, _xml_status_entity_decl);
  XML_SetElementHandler(parser, _xml_start_status_element, _xml_end_status_element);
  if (!XML_Parse(parser, data, (int)len, 1) || q.error != GS_OK) {
    if (q.error != GS_OK)
      gs_error = "Invalid XML";
    else
      gs_error = XML_ErrorString(XML_GetErrorCode(parser));
    XML_ParserFree(parser);
    return GS_INVALID;
  }

  XML_ParserFree(parser);
  if (q.status == STATUS_OK)
    return GS_OK;

  if (q.status_message[0] != '\0')
    snprintf(xml_status_error, sizeof(xml_status_error), "%s", q.status_message);
  else
    snprintf(xml_status_error, sizeof(xml_status_error), "Unknown server error");

  gs_error = xml_status_error;
  return GS_ERROR;
}
