

/*
  This program and the accompanying materials are
  made available under the terms of the Eclipse Public License v2.0 which accompanies
  this distribution, and is available at https://www.eclipse.org/legal/epl-v20.html

  SPDX-License-Identifier: EPL-2.0

  Copyright Contributors to the Zowe Project.
*/

#include <metal/metal.h>
#include <metal/stddef.h>
#include <metal/stdio.h>
#include <metal/string.h>

#ifndef METTLE
#error Non-metal C code is not supported
#endif

#include "zowetypes.h"
#include "crossmemory.h"
#include "radmin.h"
#include "zos.h"

bool secmgmtGetCallerUserID(RadminUserID *caller) {

  ACEE aceeData = {0};
  ACEE *aceeAddress = NULL;
  cmGetCallerTaskACEE(&aceeData, &aceeAddress);
  if (aceeAddress == NULL) {
    return false;
  }

  caller->length = aceeData.aceeuser[0];
  memcpy(caller->value, &aceeData.aceeuser[1], sizeof(caller->value));

  return true;
}

#define TSS_LETTERS "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
#define TSS_DIGITS "0123456789"
#define TSS_ACID_CHARS TSS_LETTERS TSS_DIGITS "@#$"
#define TSS_MAX_ACID_LENGTH 8
#define TSS_RESOURCE_CHARS TSS_LETTERS TSS_DIGITS "@#$+-_.*%"

static bool isCharInSet(char c, const char *set) {
  for (const char *member = set; *member != '\0'; member++) {
    if (c == *member) {
      return true;
    }
  }
  return false;
}

static bool isMadeOfAllowedChars(const char *value, size_t length,
                                 const char *allowedChars) {
  for (size_t i = 0; i < length; i++) {
    if (!isCharInSet(value[i], allowedChars)) {
      return false;
    }
  }

  return true;
}

bool secmgmtIsValidTSSACID(const char *value, size_t length) {
  if (length == 0) {
      return true;
  }
  if (length > TSS_MAX_ACID_LENGTH) {
      return false;
  }
  if (value == NULL || isCharInSet(value[0], TSS_DIGITS)) {
      return false;
  }
  return isMadeOfAllowedChars(value, length, TSS_ACID_CHARS);
}

bool secmgmtIsValidTSSResource(const char *value, size_t length) {
  return isMadeOfAllowedChars(value, length, TSS_RESOURCE_CHARS);
}

/*
  This program and the accompanying materials are
  made available under the terms of the Eclipse Public License v2.0 which accompanies
  this distribution, and is available at https://www.eclipse.org/legal/epl-v20.html

  SPDX-License-Identifier: EPL-2.0

  Copyright Contributors to the Zowe Project.
*/
