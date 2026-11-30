

/*
  This program and the accompanying materials are
  made available under the terms of the Eclipse Public License v2.0 which accompanies
  this distribution, and is available at https://www.eclipse.org/legal/epl-v20.html

  SPDX-License-Identifier: EPL-2.0

  Copyright Contributors to the Zowe Project.
*/

#ifndef ZIS_SERVICES_SECMGMTUTILS_H_
#define ZIS_SERVICES_SECMGMTUTILS_H_

#include "radmin.h"

bool secmgmtGetCallerUserID(RadminUserID *caller);
bool secmgmtIsValidTSSACID(const char *value, size_t length);
bool secmgmtIsValidTSSResource(const char *value, size_t length);
                                      
#endif

/*
  This program and the accompanying materials are
  made available under the terms of the Eclipse Public License v2.0 which accompanies
  this distribution, and is available at https://www.eclipse.org/legal/epl-v20.html

  SPDX-License-Identifier: EPL-2.0

  Copyright Contributors to the Zowe Project.
*/
