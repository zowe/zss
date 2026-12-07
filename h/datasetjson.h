

/*
  This program and the accompanying materials are
  made available under the terms of the Eclipse Public License v2.0 which accompanies
  this distribution, and is available at https://www.eclipse.org/legal/epl-v20.html
  
  SPDX-License-Identifier: EPL-2.0
  
  Copyright Contributors to the Zowe Project.
*/

#ifndef __DATASETJSON__
#define __DATASETJSON__ 1


#include <pthread.h>

#include "stcbase.h"
#include "json.h"
#include "xml.h"
#include "jcsi.h"

#define DATA_STREAM_BUFFER_SIZE 4096

#define SAF_AUTHORIZATION_READ 0x04
#define SAF_AUTHORIZATION_UPDATE 0x08
#define MEMBER_MAX 8
#define DATASET_PATH_MAX 44
#define DATASET_MEMBER_MAXLEN DATASET_PATH_MAX + MEMBER_MAX + 6 /* 6 is for extra characters in filepath -- //, '', () */

/* The result of one getHLQs() query. It is never modified once it has been published in a
   MetadataQueryCache. Whoever uses it holds a reference, and the last reference to be released
   frees it, so a refresh can replace the cached snapshot while another request is still reading it.
   refCount is guarded by MetadataQueryCache.lock. */
typedef struct HLQCacheSnapshot_tag{
  EntryDataSet *hlqSet;
  csi_parmblock * __ptr32 * __ptr32 parmblocks; /* one per HLQ first character */
  int refCount;
} HLQCacheSnapshot;

/* Shared by all requests to the datasetMetadata service, each of which runs in its own subtask */
typedef struct MetadataQueryCache_tag{
  pthread_mutex_t lock; /* guards snapshot and the reference counts of the snapshots */
  HLQCacheSnapshot *snapshot;
} MetadataQueryCache;

/* Shared by all requests to the VSAMdatasetContents service, each of which runs in its own subtask */
typedef struct serveVSAMCache_tag{
  pthread_mutex_t lock; /* guards acbTable and StatefulACB.inUse */
  hashtable *acbTable;
} serveVSAMCache;

typedef struct StatefulACB_tag {
  char *acb; /* contains 8-byte plist; used only by the opening request while inUse.
                NULL in an idle entry, which records EOF without retaining a live ACB. */
#define VSAM_TYPE_KSDS  1
#define VSAM_TYPE_ESDS  2
#define VSAM_TYPE_LDS   3
#define VSAM_TYPE_RRDS  4
  int type;
  union {
    char *key;
    int rba;
    int ci;
    int record;
  } argPtr;
  char *dsnUidPair; /* the key of this entry in acbTable, which the entry owns */
  int inUse;        /* TRUE while a request is using this entry, guarded by serveVSAMCache.lock */
} StatefulACB;

int streamDataset(char *filename, int recordLength, jsonPrinter *jPrinter);
int streamVSAMDataset(HttpResponse* response, char *acb, int maxRecordLength, int maxRecords, int maxBytes, int keyLoc, int keyLen, jsonPrinter *jPrinter);
void addDetailedDatasetMetadata(char *datasetName, int nameLength,
                                char *volser, int volserLength,
                                jsonPrinter *jPrinter);
void addMemberedDatasetMetadata(char *datasetName, int nameLength,
                                char *volser, int volserLength,
                                char *memberQuery, int memberLength,
                                jsonPrinter *jPrinter,
                                int includeUnprintable);
void respondWithDataset(HttpResponse* response, char* absolutePath, int jsonMode);
void respondWithVSAMDataset(HttpResponse* response, char* absolutePath, serveVSAMCache *cache, int jsonMode);
void respondWithDatasetMetadata(HttpResponse *response);
void respondWithHLQNames(HttpResponse *response, MetadataQueryCache *metadataQueryCache);
void createDatasetAndRespond(HttpResponse* response, char* absolutePath, int jsonMode);
void updateDataset(HttpResponse* response, char* absolutePath, int jsonMode);
void updateVSAMDataset(HttpResponse* response, char* absolutePath, serveVSAMCache *cache, int jsonMode);
void deleteVSAMDataset(HttpResponse* response, char* absolutePath);
void deleteDatasetFromRequest(HttpResponse* response, char* absolutePath);
void copyDatasetAndRespond(HttpResponse *response, char* sourceDataset, char* targetDataset);
char getCSIType(char* absolutePath);
bool isVsam(char CSIType);
#endif


/*
  This program and the accompanying materials are
  made available under the terms of the Eclipse Public License v2.0 which accompanies
  this distribution, and is available at https://www.eclipse.org/legal/epl-v20.html
  
  SPDX-License-Identifier: EPL-2.0
  
  Copyright Contributors to the Zowe Project.
*/

