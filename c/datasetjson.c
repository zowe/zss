

/*
  This program and the accompanying materials are
  made available under the terms of the Eclipse Public License v2.0 which accompanies
  this distribution, and is available at https://www.eclipse.org/legal/epl-v20.html
  
  SPDX-License-Identifier: EPL-2.0
  
  Copyright Contributors to the Zowe Project.
*/

#ifdef METTLE
/* HAS NOT BEEN COMPILED WITH METTLE BEFORE */
#else
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>
#include <sys/stat.h>
#include "zowetypes.h"
#include "alloc.h"
#include "utils.h"
#include "json.h"
#include "bpxnet.h"
#include "logging.h"
#include "unixfile.h"
#include "errno.h"
#ifdef __ZOWE_OS_ZOS
#include "zos.h"
#endif 

#include "charsets.h"

#include "socketmgmt.h"
#include "httpserver.h"
#include "datasetjson.h"
#include "pdsutil.h"
#include "jcsi.h"
#include "impersonation.h"
#include "dynalloc.h"
#include "utils.h"
#include "vsam.h"
#include "qsam.h"
#include "icsf.h"

#define INDEXED_DSCB      96
#define LEN_THREE_BYTES   3
#define LEN_ONE_BYTE      1
#define VOLSER_SIZE       6
#define CLASS_WRITER_SIZE 8
#define TOTAL_TEXT_UNITS  23

#define DATASET_ALLOC_TYPE_BYTE  0
#define DATASET_ALLOC_TYPE_CYL   1
#define DATASET_ALLOC_TYPE_TRK   2
#define DATASET_ALLOC_TYPE_BLOCK 3
#define DATASET_ALLOC_TYPE_KB    4
#define DATASET_ALLOC_TYPE_MB    5

#define ERROR_DECODING_DATASET            -2
#define ERROR_CLOSING_DATASET             -3
#define ERROR_OPENING_DATASET             -4
#define ERROR_ALLOCATING_DATASET          -5
#define ERROR_DEALLOCATING_DATASET        -6
#define ERROR_UNDEFINED_LENGTH_DATASET    -7
#define ERROR_BAD_DATASET_NAME            -8
#define ERROR_INVALID_DATASET_NAME        -9
#define ERROR_INCORRECT_DATASET_TYPE      -10
#define ERROR_DATASET_NOT_EXIST           -11
#define ERROR_MEMBER_ALREADY_EXISTS       -12
#define ERROR_DATASET_ALREADY_EXIST       -13
#define ERROR_DATASET_OR_MEMBER_NOT_EXIST -14
#define ERROR_VSAM_DATASET_DETECTED       -15
#define ERROR_DELETING_DATASET_OR_MEMBER  -16
#define ERROR_INVALID_JSON_BODY           -17
#define ERROR_COPY_NOT_SUPPORTED          -18
#define ERROR_COPYING_DATASET             -19

#define ERROR_MESSAGE_BUFFER_SIZE 1024
#define ERROR_MESSAGE_PRINT_SIZE ERROR_MESSAGE_BUFFER_SIZE - 128

#define DSN_MIN_LENGTH      1
#define DSN_MAX_LENGTH      44
#define MEMBER_MIN_LENGTH   1
#define MEMBER_MAX_LENGTH   8
/* Upper bound on consecutive per-record charset-conversion failures before we
   abort streaming a dataset. This is a flag-independent hard cap that guarantees
   the record loop cannot spin the CPU even if every record fails to convert
   (e.g. an SVC dump full of unmappable bytes). */
#define MAX_CONSEC_CONVERSION_FAILURES 100


static char defaultDatasetTypesAllowed[3] = {'A','D','X'};
static char clusterTypesAllowed[3] = {'C','D','I'}; /* TODO: support 'I' type DSNs */
static int clusterTypesCount = 3;
static char *datasetStart = "//'";
static char *defaultCSIFields[] ={ "NAME    ", "TYPE    ", "VOLSER  "};
static int defaultCSIFieldCount = 3;
static char *defaultVSAMCSIFields[] ={"AMDCIREC", "AMDKEY  ", "ASSOC   ", "VSAMTYPE"};
static int defaultVSAMCSIFieldCount = 4;
static char vsamCSITypes[5] = {'R', 'D', 'G', 'I', 'C'};

static char getRecordLengthType(char *dscb);
static int getMaxRecordLength(char *dscb);

//Below uses CKD 3390 numbers
static int bytesPerTrack=56664;
static int tracksPerCylinder=15;
static int bytesPerCylinder=849960;

const static int DSCB_TRACE = FALSE;

typedef struct DatasetName_tag {
  char value[44]; /* space-padded */
} DatasetName;

typedef struct DatasetMemberName_tag {
  char value[8]; /* space-padded */
} DatasetMemberName;

typedef struct DDName_tag {
  char value[8]; /* space-padded */
} DDName;

typedef struct Volser_tag {
  char value[6]; /* space-padded */
} Volser;

typedef struct DatasetMetadataQueryParms_tag {
#define DSMETA_FLAGS_ADD_QUALIFIERS 0x01
#define DSMETA_FLAGS_DETAIL         0x02
#define DSMETA_FLAGS_LIST_MEMBERS   0x04
#define DSMETA_FLAGS_MIGRATE        0x08
#define DSMETA_FLAGS_UNPRINTABLE    0x10
  unsigned char flags;
  int workAreaSize;
  char *types;
  char *resumeName;
  char *resumeCatalogName;
} DatasetMetadataQueryParms;

static int getVolserForDataset(const DatasetName *dataset, Volser *volser);
static bool memberExists(char* dsName, DynallocMemberName daMemberName);
static int getDSCB(DatasetName *dsName, char* dscb, int bufferSize);
static int setDatasetAttributesForCreation(JsonObject *object, int *configsCount, TextUnit **inputTextUnit);
int createDataset(HttpResponse* response, char* absolutePath, char* datasetAttributes, int translationLength, int* reasonCode);
static void getDatasetMetadata(const char* datasetPath, const DatasetMetadataQueryParms *queryParams, jsonPrinter *jPrinter);
static int dsnLen(const char *dsnOrMember);
static int dsnEndsWith(const char *dsn, const char *suffix, int suffixLen);
static int dsnCat(char *dsn, const char *suffix, int suffixLen);

static int getLreclOrRespondError(HttpResponse *response, const DatasetName *dsn, const char *ddPath) {
  int lrecl = 0;

  FileInfo info;
  int returnCode;
  int reasonCode;
  FILE *in = fopen(ddPath, "r");
  if (in == NULL) {
    respondWithError(response,HTTP_STATUS_NOT_FOUND,"File could not be opened or does not exist");
    return 0;
  }

  Volser volser;
  memset(&volser.value, ' ', sizeof(volser.value));

  int volserSuccess = getVolserForDataset(dsn, &volser);
  int handledThroughDSCB = FALSE;

  if (!volserSuccess){

    char dscb[INDEXED_DSCB] = {0};
    int rc = obtainDSCB1(dsn->value, sizeof(dsn->value),
                         volser.value, sizeof(volser.value),
                         dscb);
    if (rc == 0){
      if (DSCB_TRACE){
        zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "DSCB for %.*s found\n", sizeof(dsn->value), dsn->value);
        dumpbuffer(dscb,INDEXED_DSCB);
      }

      lrecl = getMaxRecordLength(dscb);
      char recordType = getRecordLengthType(dscb);
      if (recordType == 'U'){
        fclose(in);
        respondWithError(response, HTTP_STATUS_BAD_REQUEST,"Undefined-length dataset");
        return 0;
      }
      handledThroughDSCB = TRUE;
    }
  }
  if (!handledThroughDSCB){
    FileInfo info;
    fldata_t fileinfo = {0};
    char filenameOutput[100];
    int returnCode = fldata(in,filenameOutput,&fileinfo);
    zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "FLData request rc=0x%x\n",returnCode);
    if (!returnCode) {
      if (fileinfo.__recfmU) {
        fclose(in);
        respondWithError(response,  HTTP_STATUS_BAD_REQUEST,
                         "Undefined-length dataset");
        return 0;
      }
      lrecl = fileinfo.__maxreclen;
    } else {
      fclose(in);
      respondWithError(response, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                       "Could not read dataset information");
      return 0;
    }
  }
  fclose(in);

  return lrecl;
}

/*
 TODO this duplicates a lot of stremDataset. Thinking of putting conditionals on streamDataset writing to json stream, but then function becomes misleading.
 */
static char *getDatasetETag(char *filename, int recordLength, int *rc, int *eTagReturnLength) {
  
#ifdef __ZOWE_OS_ZOS
  int rcEtag = 0;
  int eTagLength = 0;
    
  // Note: to allow processing of zero-length records set _EDC_ZERO_RECLEN=Y
  int defaultSize = DATA_STREAM_BUFFER_SIZE;
  FILE *in;
  if (recordLength < 1){
    recordLength = defaultSize;
    in = fopen(filename,"rb");
  }
  else {
    in = fopen(filename,"rb, type=record");
  }

  ICSFDigest digest;
  char hash[32];

  int bufferSize = recordLength+1;
  char buffer[bufferSize];
  int contentLength = 0;
  int bytesRead = 0;
  if (in) {
    rcEtag = icsfDigestInit(&digest, ICSF_DIGEST_SHA1);
    if (rcEtag) { //if etag generation has an error, just don't send it.
      zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_WARNING,  "ICSF error for SHA etag init, %d\n",rcEtag);
    } else {
      while (!feof(in)){
        bytesRead = fread(buffer,1,recordLength,in);
        if (bytesRead > 0 && !ferror(in)) {
          rcEtag = icsfDigestUpdate(&digest, buffer, bytesRead);
          contentLength = contentLength + bytesRead;
        } else if (bytesRead == 0 && !feof(in) && !ferror(in)) {
          // empty record
        } else if (ferror(in)) {
          zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG,  "Error reading DSN=%s, rc=%d\n", filename, bytesRead);
          break;
        }
      }
    }
    fclose(in);
    if (!rcEtag) { rcEtag = icsfDigestFinish(&digest, hash); }
    if (rcEtag) {
      zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_WARNING,  "ICSF error for SHA etag, %d\n",rcEtag);
    }
  }
  else {
    zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "FAILED TO OPEN FILE\n");
  }

  *rc = rcEtag;

  if (!rcEtag) {
    // Convert hash text to hex.
    eTagLength = digest.hashLength*2;
    *eTagReturnLength = eTagLength;
    char *eTag = safeMalloc(eTagLength+1, "datasetetag");
    memset(eTag, '\0', eTagLength+1);
    simpleHexPrint(eTag, hash, digest.hashLength);
    return eTag;
  }

#else /* not __ZOWE_OS_ZOS */

  /* Currently nothing else has "datasets" */
  /* TBD: Is it really necessary to provide this empty array?
     It seems like the safest approach, not knowing anyting about the client..
   */

#endif /* not __ZOWE_OS_ZOS */
  return NULL;
}

int streamDataset(char *filename, int recordLength, jsonPrinter *jPrinter){
#ifdef __ZOWE_OS_ZOS
  // Note: to allow processing of zero-length records set _EDC_ZERO_RECLEN=Y
  int defaultSize = DATA_STREAM_BUFFER_SIZE;
  FILE *in;
  if (recordLength < 1){
    recordLength = defaultSize;
    in = fopen(filename,"rb");
  }
  else {
    in = fopen(filename,"rb, type=record");
  }

  int rcEtag;
  ICSFDigest digest;
  char hash[32];

  int bufferSize = recordLength+1;
  char buffer[bufferSize];
  jsonStartArray(jPrinter,"records");
  int contentLength = 0;
  int bytesRead = 0;
  /* Hard safety net: bound the loop independent of any cooperative flag so a
     dataset/dump that fails conversion on every record cannot spin the CPU. */
  int consecutiveFailures = 0;
  if (in) {
    rcEtag = icsfDigestInit(&digest, ICSF_DIGEST_SHA1);
    if (rcEtag) { //if etag generation has an error, just don't send it.
      zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_WARNING,  "ICSF error for SHA etag init, %d\n",rcEtag);
    }
    while (!feof(in) && !jsonCheckIOErrorFlag(jPrinter)
                     && consecutiveFailures < MAX_CONSEC_CONVERSION_FAILURES){
      bytesRead = fread(buffer,1,recordLength,in);
      if (bytesRead > 0 && !ferror(in)) {
        if (!rcEtag) { rcEtag = icsfDigestUpdate(&digest, buffer, bytesRead); }
        jsonAddUnterminatedString(jPrinter, NULL, buffer, bytesRead);
        contentLength = contentLength + bytesRead;
        /* A bad record writes a blank (see jsonConvertAndWriteBuffer) and we keep
           going so one unmappable byte doesn't truncate the whole response. Count
           consecutive conversion failures and clear the latch so the next record
           is processed; the hard cap below stops a dump that fails every record. */
        if (jsonCheckDataConversionErrorFlag(jPrinter)) {
          consecutiveFailures++;
          jsonClearDataConversionErrorFlag(jPrinter);
        } else {
          consecutiveFailures = 0;
        }
      } else if (bytesRead == 0 && !feof(in) && !ferror(in)) {
        // empty record
        jsonAddString(jPrinter, NULL, "");
      } else if (ferror(in)) {
        zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG,  "Error reading DSN=%s, rc=%d\n", filename, bytesRead);
        break;
      }
    }
    if (consecutiveFailures >= MAX_CONSEC_CONVERSION_FAILURES) {
      zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_WARNING,
              "Aborting record stream for DSN=%s after %d consecutive conversion failures\n",
              filename, consecutiveFailures);
      /* Too many conversion errors, so aborting. */
      jsonSetIOErrorFlag(jPrinter);
    }
    fclose(in);
    if (!rcEtag) { rcEtag = icsfDigestFinish(&digest, hash); }
  }
  else {
      zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "FAILED TO OPEN FILE\n");
  }

  jsonEndArray(jPrinter);

  if (!rcEtag) {
    // Convert hash text to hex.
    int eTagLength = digest.hashLength*2;
    char eTag[eTagLength+1];
    memset(eTag, '\0', eTagLength+1);
    simpleHexPrint(eTag, hash, digest.hashLength);
    jsonAddString(jPrinter, "etag", eTag);
  }

#else /* not __ZOWE_OS_ZOS */

  /* Currently nothing else has "datasets" */
  /* TBD: Is it really necessary to provide this empty array?
     It seems like the safest approach, not knowing anyting about the client..
   */
  jsonStartArray(jPrinter,"records");
  jsonEndArray(jPrinter);
  int contentLength = 0;
#endif /* not __ZOWE_OS_ZOS */
  return contentLength;
}

int streamVSAMDataset(HttpResponse* response, char *acb, int maxRecordLength, int maxRecords, int maxBytes,
                      int keyLoc, int keyLen, jsonPrinter *jPrinter) {
#ifdef __ZOWE_OS_ZOS
  int defaultSize = DATA_STREAM_BUFFER_SIZE;

  int returnCode = 0;
  int reasonCode = 0;
  RPLCommon *rpl = NULL;

  if (acb) {
    rpl = (RPLCommon *)(acb+RPL_COMMON_OFFSET+8);
  } else {
    /* TODO: should never happen, but regardless, close out the JSON before this error so it doesn't look weird? */
    zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "We were not passed an ACB.\n");
    /* respondWithError(response, HTTP_STATUS_INTERNAL_SERVER_ERROR,"Missing ACB"); should really return this */
    return 8;
  }
  int bufferSize = rpl->bufLen + 1;
  int keyBufferSize = rpl->keyLen ? rpl->keyLen + 1 : 4;
  char *buffer = safeMalloc(bufferSize, "VSAM buffer");
  char *keyBuffer = safeMalloc(keyBufferSize, "VSAM key buffer");
  memset(buffer,0,bufferSize);
  memset(keyBuffer,0,keyBufferSize);
  jsonStartArray(jPrinter,"records");

  int contentLength = 0;
  int encodedLength = 0;
  int encodedKeyLength = 0;
  char *encodedRecord = NULL;
  char *encodedKey = NULL;
  int bytesRead = 0;
  int rbaFound = 0;
  int status = 0;

  /* TODO: limit the bytes or records returned if those values are set */
  while (!(rpl->status)) {
    status = getRecord(acb, buffer, &bytesRead);
    /* TODO: if the user enters a parm to skip the first record, we can call continue in this loop after getRecord, but before JSON gets sent */
    if (bytesRead > bufferSize) {
      zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "CRITICAL ERROR: Catalog was wrong about maximum record size.\n");
      jsonAddString(jPrinter, NULL, "_ERROR: Catalog Error. Record found was too large.");
      jsonEndArray(jPrinter);
    }
    memset(buffer+bytesRead,0,bufferSize-bytesRead);
    if (rpl->keyLen) {
      memcpy(keyBuffer, buffer+keyLoc, keyLen);
      keyBuffer[keyLen] = 0;
    } else {
      rbaFound = *(int *)((rpl->rba)+4);
      zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "rbaFound = %d\n", rbaFound);
      memcpy(keyBuffer, &rbaFound, 4);
    }
    if (!bytesRead && rpl->status) {
      zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "Read 0 bytes with error: ACB=%08x, rc=%d, rplRC = %0x%06x\n", acb, status, rpl->status, rpl->feedback);
      break;
    } else if (rpl->status && (rpl->feedback & 0xFF) == 0x04) { /* TODO: extra eof info to pass into json? */
      zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "eof found after RBA %d\n", rbaFound);
      /* TODO: I suggest we remove our hashtable entry, close the ACB, and free their relative memories here - but confirm this with team first. */
      break;
    } else {
      contentLength = contentLength + bytesRead;
      if (rpl->keyLen) {
        zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "found (\"%s\",\"%s\") Total bytes = %d.\n", keyBuffer, buffer, contentLength);
      } else{
        zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "found (0x%08x,\"%s\") Total bytes = %d.\n", *(int *)keyBuffer, buffer, contentLength);
      }
      encodedRecord = encodeBase64(NULL, buffer, bytesRead, &encodedLength, 1);
      encodedKey = encodeBase64(NULL, keyBuffer, keyLen ? keyLen : 4, &encodedKeyLength, 1);
      jsonStartObject(jPrinter, NULL);
      jsonAddString(jPrinter, "key", encodedKey);
      jsonAddString(jPrinter, "record", encodedRecord);
      jsonEndObject(jPrinter);
      safeFree(encodedRecord, encodedLength);
      safeFree(encodedKey, encodedKeyLength);
    }
    if (rpl->status) zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "New Error: ACB=%08x, rc=%d, rplRC = %02x%06x\n", acb, status, rpl->status, rpl->feedback);
  }

  jsonEndArray(jPrinter);
  safeFree(buffer, bufferSize);
  safeFree(keyBuffer, keyBufferSize);

#else /* not __ZOWE_OS_ZOS */

  /* Currently nothing else has VSAM */
  /* TBD: Is it really necessary to provide this empty array?
     It seems like the safest approach, not knowing anything about the client..
   */
  jsonStartArray(jPrinter,"records");
  jsonEndArray(jPrinter);
  int contentLength = 0;
#endif /* not __ZOWE_OS_ZOS */
  return contentLength;
}


static void addDetailsFromDSCB(char *dscb, jsonPrinter *jPrinter, int *isPDS) {
#ifdef __ZOWE_OS_ZOS

    int posOffset = 44;

    int blockSize = (dscb[86-posOffset] << 8 | dscb[87-posOffset]);

    int scxtvMult = 1;
    int primarySizeDiv = 1;
    char spac = (dscb[94-posOffset]);
    int sizeType = DATASET_ALLOC_TYPE_BYTE;
    if ((spac & 0xc0) == 0xc0){
      jsonAddString(jPrinter, "space", "CYL");
      sizeType=DATASET_ALLOC_TYPE_CYL;
    } else if (spac & 0x80){
      if (spac & 0x10){
        char cxtf = (dscb[79-posOffset]);
        if (cxtf & 0x80){
          zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "scxtv original blklen!\n");
        }
        if (cxtf & 0x40){
          jsonAddString(jPrinter, "space", "MB");
          sizeType=DATASET_ALLOC_TYPE_MB;
          primarySizeDiv = 1048576;
        } else if (cxtf & 0x20){
          jsonAddString(jPrinter, "space", "KB");
          sizeType=DATASET_ALLOC_TYPE_KB;
          primarySizeDiv = 1024;
        } else if (cxtf & 0x10){
          jsonAddString(jPrinter, "space", "BYTE");
        }
        if (cxtf & 0x08){
          scxtvMult=256;
        }
        if (cxtf & 0x04){
          scxtvMult=65536;
        }
      } else{
        jsonAddString(jPrinter, "space", "TRK");
        sizeType=DATASET_ALLOC_TYPE_TRK;
      }
    } else if (spac & 0x40){
      jsonAddString(jPrinter, "space", "BLK");
      sizeType=DATASET_ALLOC_TYPE_BLOCK;
      primarySizeDiv = blockSize;
    } else{
      jsonAddString(jPrinter, "space", "TRK");
      sizeType=DATASET_ALLOC_TYPE_TRK;
      zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "spac ABS!\n");
    }

    int scxtv = (dscb[80-posOffset] << 8 | dscb[81-posOffset]);
    int scal3 = (dscb[95-posOffset] << 16 | dscb[96-posOffset] << 8 | dscb[97-posOffset]);
    
    uint32_t lowcyl = dscb[109-posOffset]<<24 | ((dscb[110-posOffset]&0xf0)<<16) | dscb[107-posOffset]<<8 | dscb[108-posOffset];
    uint32_t highcyl = dscb[113-posOffset]<<24 | ((dscb[114-posOffset]&0xf0)<<16) | dscb[111-posOffset]<<8 | dscb[112-posOffset];
    uint32_t lowtrk = dscb[110-posOffset]&0x0f;
    uint32_t hightrk = dscb[114-posOffset]&0x0f;

    uint32_t diffcyl = highcyl-lowcyl;
    uint32_t difftrk = hightrk-lowtrk +1;
    zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "diff cyl 0x%x - 0x%x, trk 0x%x - 0x%x is (%d cyl, %d trk)\n", highcyl, lowcyl, hightrk, lowtrk, diffcyl, difftrk);

    uint64_t primarySizeBytes = (diffcyl * bytesPerCylinder) + (difftrk * bytesPerTrack);
    /* debugging of interesting size types
    printf("primarySizeBytes is %lld\n", primarySizeBytes);
    if (sizeType==DATASET_ALLOC_TYPE_MB) {
      printf("size mb=%lld\n", primarySizeBytes/primarySizeDiv);
    } else if (sizeType==DATASET_ALLOC_TYPE_KB) {
      printf("size kb=%lld\n", primarySizeBytes/primarySizeDiv);
    } else if (sizeType==DATASET_ALLOC_TYPE_BLOCK) {
      printf("size blk=%lld\n",primarySizeBytes/blockSize);
    }
    */
    if(scxtv) {
      if (sizeType==DATASET_ALLOC_TYPE_BLOCK) { //observationally special case
        if (primarySizeDiv > 0) {
          jsonAddInt(jPrinter, "secnd", ((scxtvMult * scxtv) * scal3) / primarySizeDiv);
        } else {
          jsonAddInt(jPrinter, "secnd", 0);
        }
      } else {
        jsonAddInt(jPrinter, "secnd", scxtvMult * scxtv);
      }
    } else {
      jsonAddInt(jPrinter, "secnd", scal3);
    }
    
    if (sizeType==DATASET_ALLOC_TYPE_CYL) { //cyl & track prime size seems to work reliably based on extent info
      jsonAddInt(jPrinter, "prime", primarySizeBytes/bytesPerCylinder);
    } else if (sizeType==DATASET_ALLOC_TYPE_TRK) {
      jsonAddInt(jPrinter, "prime", primarySizeBytes/bytesPerTrack);
    } else { //but other types, the extent info is way too large, so these numbers observed to be closer, often correct.
      if (scxtv) {
        zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "scal3=%d, blocksize=%d, primarySizeDiv=%d, scxtv=%d\n", scal3, blockSize, primarySizeDiv, scxtv);
        if (primarySizeDiv > 0) {
          if (sizeType==DATASET_ALLOC_TYPE_BLOCK) { //works sometimes, but not always.
            jsonAddInt(jPrinter, "prime", (scal3 * blockSize) / primarySizeDiv);
          } else {
            //this works well for block sizes like 32720 or 27990, but returns somewhat larger than expected values for small block sizes like 320
            jsonAddInt(jPrinter, "prime", ((scal3 * blockSize) * (bytesPerTrack/blockSize)) / primarySizeDiv);
          }
        } else {
            jsonAddInt(jPrinter, "prime", 0);
        }
      } else {
        jsonAddInt(jPrinter, "prime", scal3);
      }
    }

    int recfm = dscb[84-posOffset];
    
    jsonStartObject(jPrinter,"recfm");
    {
      char recLen;
      if ((recfm & 0xC0) == 0xC0){/*undefined*/
        jsonAddString(jPrinter,"recordLength","U");
        recLen = 'U';
      }
      else if (recfm & 0x80){/*fixed*/
        jsonAddString(jPrinter,"recordLength","F");
        recLen = 'F';
      }
      else if (recfm & 0x40){/*variable*/
        jsonAddString(jPrinter,"recordLength","V");
        recLen = 'V';
      }
      
      if (recfm & 0x10){/*blocked*/
        jsonAddBoolean(jPrinter,"isBlocked",TRUE);
      }
      if (recfm & 0x0f){/*standard (or spanned?!)*/
        if (recLen == 'V'){
          jsonAddBoolean(jPrinter,"isSpanned",TRUE);
        }
        else if (recLen == 'F'){
          jsonAddBoolean(jPrinter,"isStandard",TRUE);
        }
      }
      
      if (recfm & 0x04){
        jsonAddString(jPrinter,"carriageControl","ansi");
      }
      else if (recfm & 0x02){
        jsonAddString(jPrinter,"carriageControl","machine");
      }
      else{
        jsonAddString(jPrinter,"carriageControl","unknown");
      }
    }
    jsonEndObject(jPrinter);


    int dsorgHigh = dscb[82-posOffset];
    int isUnmovable = FALSE;

    jsonStartObject(jPrinter,"dsorg");
    {
      if (dsorgHigh & 0x40){/*Physical Sequential / PS*/
        jsonAddString(jPrinter,"organization","sequential");
      }
      else if (dsorgHigh & 0x20){/*Direct Organization / DA*/
  
      }
      else if (dsorgHigh & 0x10){/*BTAM or QTAM / CX*/
  
      }
      else if (dsorgHigh & 0x02){ /*Partitioned / PO*/
        int pdsCheck = dscb[78-posOffset] & 0x0a;
        if (pdsCheck == 0x0a){/*pdse & pdsex = hfs*/
          jsonAddString(jPrinter,"organization","hfs");
        }
        else{
          *isPDS = TRUE;
          jsonAddString(jPrinter,"organization","partitioned");
          jsonAddBoolean(jPrinter,"isPDSDir",TRUE);
          if (pdsCheck == 0x08){ /*only pdse = pdse*/
            jsonAddBoolean(jPrinter,"isPDSE",TRUE);
          }
          else{
          /*is pds*/
          }
        }
      }
      if (dsorgHigh & 0x01){
        isUnmovable = TRUE;
      }
      
      int dsorgLow = dscb[83-posOffset];
  
      if (dsorgLow & 0x80){/*Graphics / GS*/
  
      }
      else if (dsorgLow & 0x08){/*VSAM*/
        jsonAddString(jPrinter,"organization","vsam");
        int keylen = dscb[90-posOffset] << 12;
        int keyoffset = dscb[91-posOffset] << 8;
        jsonAddInt(jPrinter,"keylen",keylen);
        jsonAddInt(jPrinter,"keyoffset",keyoffset);
      }
      
      int lrecl = (dscb[88-posOffset] << 8) | dscb[89-posOffset];
      jsonAddInt(jPrinter,"maxRecordLen",lrecl);
      
      jsonAddInt(jPrinter,"totalBlockSize",blockSize);  

    }
    jsonEndObject(jPrinter);

    
#endif /* __ZOWE_OS_ZOS */
}

#ifdef __ZOWE_OS_ZOS
/* https://www.ibm.com/support/knowledgecenter/en/SSLTBW_2.1.0/com.ibm.zos.v2r1.idas300/s3013.htm */
static int isPartionedDataset(char *dscb) {
  int posOffset = 44;
  int dsorgHigh = dscb[82-posOffset];

  if (dsorgHigh & 0x02) {
    return TRUE;
  }

  return FALSE;
}
#endif

static bool isSupportedWriteDsorg(char *dscb, bool *isPds) {
  int posOffset = 44;
  int dsorgHigh = dscb[82-posOffset];

  if (dsorgHigh & 0x40){/*Physical Sequential / PS*/
    return true;
  }
  else if (dsorgHigh & 0x20){/*Direct Organization / DA*/
    return false;
  }
  else if (dsorgHigh & 0x10){/*BTAM or QTAM / CX*/
    return false;
  }
  else if (dsorgHigh & 0x02){ /*Partitioned / PO*/
    int pdsCheck = dscb[78-posOffset] & 0x0a;
    if (pdsCheck == 0x0a){/*pdse & pdsex = hfs*/
      return false;
    }
    else{
      *isPds = true;
      return true;
    }
  }
  if (dsorgHigh & 0x01){//"unmovable"
    return false;
  }
      
  int dsorgLow = dscb[83-posOffset];
    
  if (dsorgLow & 0x80){/*Graphics / GS*/
    return false;
  }
  else if (dsorgLow & 0x08){/*VSAM*/
    return false;
  }
}

static int obtainDSCB1(const char *dsname, unsigned int dsnameLength,
                       const char *volser, unsigned int volserLength,
                       char *dscb1) {

#define DSCB1_SIZE                    96

#define SVC27_WORKAREA_SIZE           140
#define SVC27_OPCODE_SEARCH           0xC100
#define SVC27_OPCODE_SEEK             0xC080

#define SVC27_OPTION_NO_TIOT_ENQ      0x80
#define SVC27_OPTION_NO_DUMMY_DSCB1   0x40
#define SVC27_OPTION_NO_CAT_ALLOC     0x20
#define SVC27_OPTION_HIDE_NAME        0x10
#define SVC27_OPTION_EADSCB_OK        0x08

  char resolvedVolser[VOLSER_SIZE+1] = {0};

  if (volser[0] == '&'){
    int rc = 0;
    int rsn = 0;
    char *result = resolveSymbol(volser, &rc, &rsn);
    if (result != NULL && rc == 0){
      snprintf(resolvedVolser, VOLSER_SIZE+1, "%s", result);
      safeFree(result, strlen(result));
    } else if (rc) {
      zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_WARNING, "symbol lookup error rc=0x%x rsn=0x%x\n", rc, rsn);
      return rc;
    }
  }

  ALLOC_STRUCT31(
    STRUCT31_NAME(mem31),
    STRUCT31_FIELDS(
      char dsnameSpacePadded[44];
      char volserSpacePadded[6];
      char workArea[SVC27_WORKAREA_SIZE];
      __packed struct {
        int operationCode : 16;
        int option        : 8;
        int dscbNumber    : 8;
        char * __ptr32 dsname;
        char * __ptr32 volser;
        char * __ptr32 workArea;
      } parmList;
    )
  );

  memset(mem31->dsnameSpacePadded, ' ', sizeof(mem31->dsnameSpacePadded));
  memcpy(mem31->dsnameSpacePadded, dsname, dsnameLength);
  memset(mem31->volserSpacePadded, ' ', sizeof(mem31->volserSpacePadded));
  memcpy(mem31->volserSpacePadded, volser[0] == '&' ? resolvedVolser: volser, volserLength);

  memset(mem31->workArea, 0, sizeof(mem31->workArea));

  mem31->parmList.operationCode = SVC27_OPCODE_SEARCH;
  mem31->parmList.option = SVC27_OPTION_EADSCB_OK;
  mem31->parmList.dscbNumber = 0;
  mem31->parmList.dsname = mem31->dsnameSpacePadded;
  mem31->parmList.volser =  mem31->volserSpacePadded;
  mem31->parmList.workArea = mem31->workArea;

  int rc = 0;

  __asm(
      "         LA    1,0(%1)                                                  \n"
      "         SVC   27                                                       \n"
      "         ST    15,%0                                                    \n"
      : "=m"(rc)
      : "r"(&mem31->parmList)
      : "r0", "r15"
  );

  memcpy(dscb1, mem31->workArea, DSCB1_SIZE);

  FREE_STRUCT31(
    STRUCT31_NAME(mem31)
  );

  return rc;
}

#ifdef __ZOWE_OS_ZOS
void addDetailedDatasetMetadata(char *datasetName, int nameLength,
                                char *volser, int volserLength,
                                jsonPrinter *jPrinter) {

  int isPDS = FALSE;
  zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "Going to check dataset %s attributes\n",datasetName);
  char dscb[INDEXED_DSCB] = {0};
  int rc = obtainDSCB1(datasetName, nameLength,
                       volser, volserLength,
                       dscb);
  if (rc == 0){
    if (DSCB_TRACE){
      zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "DSCB for %s found\n",datasetName);
      dumpbuffer(dscb,INDEXED_DSCB);
    }
    addDetailsFromDSCB(dscb,jPrinter,&isPDS);
  }
  else{
    char buffer[100];
    sprintf(buffer,"Type 1 or 8 DSCB for dataset %s not found",datasetName);
    jsonAddString(jPrinter,"error",buffer);
  }
}
#endif /* __ZOWE_OS_ZOS */

#ifdef __ZOWE_OS_ZOS
void addMemberedDatasetMetadata(char *datasetName, int nameLength,
                                char *volser, int volserLength,
                                char *memberQuery, int memberLength,
                                jsonPrinter *jPrinter,
                                int includeUnprintable) {

  int isPDS = FALSE;
  char dscb[INDEXED_DSCB] = {0};
  int rc = obtainDSCB1(datasetName, nameLength,
                       volser, volserLength,
                       dscb);

  if (rc != 0) {
    char buffer[100];
    sprintf(buffer, "Type 1 or 8 DSCB for dataset %s not found", datasetName);
    jsonAddString(jPrinter, "error", buffer);
    return;
  }

  /* Use the DSCB to determine if it's
   * a PDS or not, then free the
   * memory.
   */
  isPDS = isPartionedDataset(dscb);

  /* If it's not a PDS, we exit. */
  if (!isPDS) {
    zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "Cannot print members. Selected dataset is not a PDS.");
    return;
  }

  char *theQuery = (memberLength < 1) ? "*":memberQuery;
  if (memberLength < 1){ memberLength = 1;}
  StringList *memberList = getPDSMembers(datasetName);
  int memberCount = stringListLength(memberList);
  zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "--PDS %s has %d members\n",datasetName,memberCount);
  if (memberCount > 0){
    jsonStartArray(jPrinter,"members");
    StringListElt *stringElement = firstStringListElt(memberList);
    for (int i = 0; i < memberCount; i++){
      char *memberName = stringElement->string;
      if (matchWithWildcards(theQuery,memberLength,memberName,8,0)) {
        char percentName[8 * 3 + 1] = {0};
        int namePos = 0;
        int containsUnprintable = FALSE;
        for (int j = 0; j < 8; j++) {
          if (memberName[j] < 0x40){
            containsUnprintable = TRUE;
            if (includeUnprintable == FALSE){
              break;
            }
            zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "Member pos=%d has hex of 0x%x, will change.\n",j,memberName[j]);
            zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "Member name: %s, percent name:%s\n",memberName,percentName);
            sprintf(&percentName[namePos],"%%%2.2x",memberName[j]);
            zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "After: percentName: %s\n",percentName);
            namePos = namePos+3;
          }
          else {
            percentName[namePos] = memberName[j];
            namePos++;
          }
        }

        if (containsUnprintable == FALSE || includeUnprintable == TRUE){
          percentName[namePos] = '\0';

          jsonStartObject(jPrinter,NULL);
          {
            jsonAddString(jPrinter,"name",percentName);
          }
          jsonEndObject(jPrinter);

        }
      }
      stringElement = stringElement->next;
    }
    jsonEndArray(jPrinter);
  }
  SLHFree(memberList->slh);
}
#endif /* __ZOWE_OS_ZOS */

#ifdef __ZOWE_OS_ZOS

#define DSPATH_PREFIX   "//\'"
#define DSPATH_SUFFIX   "\'"

static bool isDatasetPathValid(const char *path) {

  /* Basic check. The fopen() dataset path format is //'dsn(member)' */

  /* Min dataset file name:
   * //'              - 3
   * min ds name      - 1
   * '                - 1
   */
#define PATH_MIN_LENGTH 5

  /* Max dataset file name:
   * //'              - 3
   * man ds name      - 44
   * (                - 1
   * max member name  - 8
   * )                - 1
   * '                - 1
   */
#define PATH_MAX_LENGTH 58

  size_t pathLength = strlen(path);

  if (pathLength < PATH_MIN_LENGTH || PATH_MAX_LENGTH < pathLength) {
    return false;
  }

  if (memcmp(path, DSPATH_PREFIX, strlen(DSPATH_PREFIX))) {
    return false;
  }
  if (memcmp(&path[pathLength - 1], DSPATH_SUFFIX, strlen(DSPATH_SUFFIX))) {
    return false;
  }

  const char *dsnStart = path + strlen(DSPATH_PREFIX);
  const char *dsnEnd = path + pathLength - 1 - strlen(DSPATH_SUFFIX);

  const char *leftParen = strchr(dsnStart, '(');
  const char *rightParen = strchr(dsnStart, ')');

  if (!leftParen ^ !rightParen) {
    return false;
  }

  if (leftParen) {

    ptrdiff_t dsnLength = leftParen - dsnStart;
    if (dsnLength < DSN_MIN_LENGTH || DSN_MAX_LENGTH < dsnLength) {
      return false;
    }

    if (rightParen != dsnEnd) {
      return false;
    }

    ptrdiff_t memberNameLength = rightParen - leftParen - 1;
    if (memberNameLength < MEMBER_MIN_LENGTH || MEMBER_MAX_LENGTH < memberNameLength) {
      return false;
    }

  } else {

    ptrdiff_t dsnLength = dsnEnd - dsnStart + 1;
    if (dsnLength < DSN_MIN_LENGTH || DSN_MAX_LENGTH < dsnLength) {
      return false;
    }

  }

#undef PATH_MIN_LENGTH
#undef PATH_MAX_LENGTH

  return true;

}

static void extractDatasetAndMemberName(const char *datasetPath,
                                        DatasetName *dsn,
                                        DatasetMemberName *memberName) {

  memset(&dsn->value, ' ', sizeof(dsn->value));
  memset(&memberName->value, ' ', sizeof(memberName->value));

  size_t pathLength = strlen(datasetPath);

  const char *dsnStart = datasetPath + strlen(DSPATH_PREFIX);
  const char *leftParen = strchr(datasetPath, '(');

  if (leftParen) {
    memcpy(dsn->value, dsnStart, leftParen - dsnStart);
    const char *rightParen = strchr(datasetPath, ')');
    memcpy(memberName->value, leftParen + 1, rightParen - leftParen - 1);
  } else {
    memcpy(dsn->value, dsnStart,
           pathLength - strlen(DSPATH_PREFIX""DSPATH_SUFFIX));
  }

  for (int i = 0; i < sizeof(dsn->value); i++) {
    dsn->value[i] = toupper(dsn->value[i]);
  }

  for (int i = 0; i < sizeof(memberName->value); i++) {
    memberName->value[i] = toupper(memberName->value[i]);
  }

}

#undef DSPATH_PREFIX
#undef DSPATH_SUFFIX

static void getDYNALLOCErrorCodeAndMsg(int rc, int sysRC, int sysRSN,
                                       const DynallocDatasetName *dsn,
                                       const DynallocMemberName *member,
                                       const char *site,
                                       char* responseMessage,
                                       int* responseCode) {

  if (rc ==  RC_DYNALLOC_SVC99_FAILED && sysRC == 4) {

    if (sysRSN == 0x020C0000 || sysRSN == 0x02100000) {
      *responseCode = HTTP_STATUS_FORBIDDEN;
      sprintf(responseMessage, "Dataset \'%44.44s(%8.8s)\' busy (%s)",
                        dsn->name, member->name, site);
      return;
    }

    if (sysRSN == 0x02180000) {
      *responseCode = HTTP_STATUS_NOT_FOUND;
      sprintf(responseMessage, "Device not available for dataset \'%44.44s(%8.8s)\' "
                        "(%s)", dsn->name, member->name, site);
      return;
    }

    if (sysRSN == 0x023C0000) {
      *responseCode = HTTP_STATUS_NOT_FOUND;
      sprintf(responseMessage, "Catalog not available for dataset \'%44.44s(%8.8s)\' "
                        "(%s)", dsn->name, member->name, site);
      return;
    }

  }

  *responseCode = HTTP_STATUS_INTERNAL_SERVER_ERROR;
  sprintf(responseMessage, "DYNALLOC failed with RC = %d, DYN RC = %d, RSN = 0x%08X, "
                    "dsn=\'%44.44s(%8.8s)\', (%s)", rc, sysRC, sysRSN,
                    dsn->name, member->name, site);
}

#define IS_DAMEMBER_EMPTY($member) \
  (!memcmp(&($member), &(DynallocMemberName){"        "}, sizeof($member)))

static void updateDatasetWithJSONInternal(HttpResponse* response,
                                          const char *datasetPath, /* backward compatibility */
                                          const DatasetName *dsn,
                                          const DDName *ddName,
                                          JsonObject *json) {

  char ddPath[16];
  snprintf(ddPath, sizeof(ddPath), "DD:%8.8s", ddName->value);

  JsonArray *recordArray = jsonObjectGetArray(json,"records");
  int recordCount = jsonArrayGetCount(recordArray);
  int maxRecordLength = 80;
  int isFixed = FALSE;

  /*Check if valid type of dataset to be written to*/
  Volser volser;
  memset(&volser.value, ' ', sizeof(volser.value));

  int volserSuccess = getVolserForDataset(dsn, &volser);
  if (!volserSuccess){

    char dscb[INDEXED_DSCB] = {0};
    int rc = obtainDSCB1(dsn->value, sizeof(dsn->value),
                         volser.value, sizeof(volser.value),
                         dscb);
    if (rc == 0){
      if (DSCB_TRACE){
        zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "DSCB for %.*s found\n", sizeof(dsn->value), dsn->value);
        dumpbuffer(dscb,INDEXED_DSCB);
      }
      bool isPds = false;
      if (!isSupportedWriteDsorg(dscb, &isPds)) {
        respondWithError(response, HTTP_STATUS_BAD_REQUEST,"Unsupported dataset type");
        return;
      } else if (isPds) {
        bool isMember = false;
        int memberStart=44;
        int memberEnd=memberStart+8;
        for (int i = memberStart; i < memberEnd; i++){
          if (*(dsn->value+i) != 0x40){
            isMember = true;
            break;
          }
        }
        if (!isMember){
          respondWithError(response, HTTP_STATUS_BAD_REQUEST, "Overwrite of PDS not supported");
          return;
        }
      }
      
      maxRecordLength = getMaxRecordLength(dscb);
      char recordType = getRecordLengthType(dscb);
      if (recordType == 'F'){
        isFixed = TRUE;
      } else if (recordType == 'U') {
        respondWithError(response, HTTP_STATUS_BAD_REQUEST,"Undefined-length dataset");
        return;
      }
    }
  }
  else{
    zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "fallback for record length discovery\n");
    fldata_t fileinfo = {0};
    char filenameOutput[100];
    FILE *datasetRead = fopen(datasetPath, "rb, recfm=*, type=record");
    if (datasetRead == NULL) {
      respondWithError(response,HTTP_STATUS_NOT_FOUND,"File could not be opened or does not exist");
      return;
    }

    int returnCode = fldata(datasetRead,filenameOutput,&fileinfo);
    zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "FLData request rc=0x%x\n",returnCode);
    fflush(stdout);
    if (!returnCode) {
      zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_WARNING, 
             "fldata concat=%d, mem=%d, hiper=%d, temp=%d, vsam=%d, hfs=%d, device=%s\n",
             fileinfo.__dsorgConcat, fileinfo.__dsorgMem, fileinfo.__dsorgHiper,
             fileinfo.__dsorgTemp, fileinfo.__dsorgVSAM, fileinfo.__dsorgHFS, fileinfo.__device);

      if (fileinfo.__dsorgVSAM || fileinfo.__dsorgHFS || fileinfo.__dsorgHiper) {
        respondWithError(response, HTTP_STATUS_BAD_REQUEST, "Dataset type not supported");
        fclose(datasetRead);
        return;
      }
      if (fileinfo.__maxreclen){
        maxRecordLength = fileinfo.__maxreclen;
      }
      else {
        respondWithError(response,HTTP_STATUS_INTERNAL_SERVER_ERROR,"Could not discover record length");
        fclose(datasetRead);
        return;
      }
      if (fileinfo.__recfmF) {
        isFixed = TRUE;
      } else if (fileinfo.__recfmU) {
        respondWithError(response, HTTP_STATUS_BAD_REQUEST,"Undefined-length dataset");
        fclose(datasetRead);
        return;
      }
    }
    else {
      respondWithError(response,HTTP_STATUS_INTERNAL_SERVER_ERROR,"Could not read dataset information");
      fclose(datasetRead);
      return;
    }
    fclose(datasetRead);
  }
  /*end dataset type check*/


  /*record length validation*/
  for ( int i = 0; i < recordCount; i++) {
    Json *item = jsonArrayGetItem(recordArray,i);
    if (jsonIsString(item) == TRUE) {
      char *jsonString = jsonAsString(item);
      int recordLength = strlen(jsonString);
      if (recordLength > maxRecordLength) {
        for (int j = recordLength; j > maxRecordLength-1; j--){
          if (jsonString[j] > 0x40){
            zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "Invalid record for dataset, recordLength=%d but max for dataset is %d\n", recordLength, maxRecordLength);
            char errorMessage[ERROR_MESSAGE_BUFFER_SIZE];
            if (recordLength > ERROR_MESSAGE_PRINT_SIZE) {
              snprintf(errorMessage, sizeof(errorMessage), "Record #%d with contents \"%.*s..\" is longer than the max record length of %d", i+1, ERROR_MESSAGE_PRINT_SIZE, jsonString, maxRecordLength);
            } else {
              snprintf(errorMessage, sizeof(errorMessage), "Record #%d with contents \"%s\" is longer than the max record length of %d", i+1, jsonString, maxRecordLength);
            }
            respondWithError(response, HTTP_STATUS_BAD_REQUEST,errorMessage);
            return;
          } 
        }
        recordLength = maxRecordLength;
      }
      if (isFixed && recordLength < maxRecordLength) {
        zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "UPDATE DATASET: record given for fixed datset less than maxLength=%d, len=%d, data:%s\n",maxRecordLength,recordLength,jsonString);
      }
    }
    else {
      zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "Incorrectly formatted array!\n");
      char errorMessage[ERROR_MESSAGE_BUFFER_SIZE];
      snprintf(errorMessage, sizeof(errorMessage), "Array position %d is not a string, but must be for record updating",i);
      respondWithError(response, HTTP_STATUS_BAD_REQUEST,errorMessage);
      return;
    }
  }
  /*passed record length check and type check*/

  FILE *outDataset = fopen(datasetPath, "wb, recfm=*, type=record");
  if (outDataset == NULL) {
    respondWithError(response,HTTP_STATUS_NOT_FOUND,"File could not be opened or does not exist");
    return;
  }

  int bytesWritten = 0;
  int recordsWritten = 0;
  char recordBuffer[maxRecordLength+1];

  ICSFDigest digest;
  char hash[32];

  int rcEtag = icsfDigestInit(&digest, ICSF_DIGEST_SHA1);
  if (rcEtag) { //if etag generation has an error, just don't send it.
    zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_WARNING,  "ICSF error for SHA etag init for write, %d\n",rcEtag);
  }

  for (int i = 0; i < recordCount; i++) {
    char *record = jsonArrayGetString(recordArray,i);
    int recordLength = strlen(record);
    if (recordLength == 0) { //this is a hack, which will be removed as we move away from fwrite
      record = " ";
      recordLength = 1;
    }
    int len;
    if (isFixed) {
      // pad with spaces/or trim if needed
      len = snprintf (recordBuffer, sizeof(recordBuffer), "%-*s", maxRecordLength, record);
    } else {
      // trim if needed
      len = snprintf (recordBuffer, sizeof(recordBuffer), "%s", record);
    }
    bytesWritten = fwrite(recordBuffer,1,len,outDataset);
    recordsWritten++;
    if (bytesWritten < 0 && ferror(outDataset)){
      zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "Error writing to dataset, rc=%d\n", bytesWritten);
      respondWithError(response,HTTP_STATUS_INTERNAL_SERVER_ERROR,"Error writing to dataset");
      fclose(outDataset);
      break;
    } else if (!rcEtag) {
      rcEtag = icsfDigestUpdate(&digest, recordBuffer, bytesWritten);
    }
  }
  
  if (!rcEtag) { rcEtag = icsfDigestFinish(&digest, hash); }
  if (rcEtag) {
    zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_WARNING,  "ICSF error for SHA etag, %d\n",rcEtag);
  }

  /*success!*/

  jsonPrinter *p = respondWithJsonPrinter(response);
  setResponseStatus(response, 201, "Created");
  setDefaultJSONRESTHeaders(response);
  writeHeader(response);
  jsonStart(p);

  char msgBuffer[128];
  snprintf(msgBuffer, sizeof(msgBuffer), "Updated dataset %s with %d records", datasetPath, recordsWritten);
  jsonAddString(p, "msg", msgBuffer);

  if (!rcEtag) {
    // Convert hash text to hex.
    int eTagLength = digest.hashLength*2;
    char eTag[eTagLength+1];
    memset(eTag, '\0', eTagLength);
    int len = digest.hashLength;
    simpleHexPrint(eTag, hash, digest.hashLength);
    jsonAddString(p, "etag", eTag);
  }
  jsonEnd(p);

  finishResponse(response);

  fclose(outDataset);
}

static void updateDatasetWithJSON(HttpResponse *response, JsonObject *json, char *datasetPath,
                                  const char *lastEtag, bool force) {

  HttpRequest *request = response->request;

  if (!isDatasetPathValid(datasetPath)) {
    respondWithError(response, HTTP_STATUS_BAD_REQUEST, "Invalid dataset name");
    return;
  }

  if (!lastEtag && !force) {
    respondWithError(response, HTTP_STATUS_BAD_REQUEST, "No etag given");
    return;
  }

  DatasetName dsn;
  DatasetMemberName memberName;
  extractDatasetAndMemberName(datasetPath, &dsn, &memberName);
  
  DynallocDatasetName daDsn;
  DynallocMemberName daMember;
  memcpy(daDsn.name, dsn.value, sizeof(daDsn.name));
  memcpy(daMember.name, memberName.value, sizeof(daMember.name));
  DynallocDDName daDDname = {.name = "????????"};

  int daRC = RC_DYNALLOC_OK, daSysRC = 0, daSysRSN = 0;
  daRC = dynallocAllocDataset(
      &daDsn,
      IS_DAMEMBER_EMPTY(daMember) ? NULL : &daMember,
      &daDDname,
      DYNALLOC_DISP_OLD,
      DYNALLOC_ALLOC_FLAG_NO_CONVERSION | DYNALLOC_ALLOC_FLAG_NO_MOUNT,
      &daSysRC, &daSysRSN
  );

  if (daRC != RC_DYNALLOC_OK) {
    zowelog(NULL, LOG_COMP_DATASERVICE, ZOWE_LOG_DEBUG,
            "error: ds alloc dsn=\'%44.44s\', member=\'%8.8s\', dd=\'%8.8s\',"
            " rc=%d sysRC=%d, sysRSN=0x%08X (update)\n",
            daDsn.name, daMember.name, daDDname.name, daRC, daSysRC, daSysRSN, "update");

    char responseMessage[100];
    int responseCode = 0;

    getDYNALLOCErrorCodeAndMsg(daRC, daSysRC, daSysRSN,
                             &daDsn, &daMember, "w", responseMessage, &responseCode);
    respondWithMessage(response, responseCode, responseMessage);
    return;
  }

  zowelog(NULL, LOG_COMP_DATASERVICE, ZOWE_LOG_DEBUG,
          "debug: updating dsn=\'%44.44s\', member=\'%8.8s\', dd=\'%8.8s\'\n",
          daDsn.name, daMember.name, daDDname.name);

  DDName ddName;
  memcpy(&ddName.value, &daDDname.name, sizeof(ddName.value));

  char ddPath[16];
  snprintf(ddPath, sizeof(ddPath), "DD:%8.8s", ddName.value);

  int eTagRC = 0;
  if (!force) { //do not write dataset if current contents do not match contents client expected, unless forced
    int eTagReturnLength = 0;
    int lrecl = getLreclOrRespondError(response, &dsn, ddPath);
    if (lrecl) {
      char *eTag = getDatasetETag(ddPath, lrecl, &eTagRC, &eTagReturnLength);
      zowelog(NULL, LOG_COMP_DATASERVICE, ZOWE_LOG_INFO, "Given etag=%s, current etag=%s\n",lastEtag, eTag);
      if (!eTag) {
        respondWithError(response, HTTP_STATUS_INTERNAL_SERVER_ERROR, "Could not generate etag");
      } else if (strcmp(eTag, lastEtag)) {
        respondWithError(response, HTTP_STATUS_BAD_REQUEST, "Provided etag did not match system etag. To write, read the dataset again and resolve the difference, then retry.");
        safeFree(eTag,eTagReturnLength+1);
      } else {
        safeFree(eTag,eTagReturnLength+1);
        updateDatasetWithJSONInternal(response, datasetPath, &dsn, &ddName, json);
      }
    }
  } else {
    updateDatasetWithJSONInternal(response, datasetPath, &dsn, &ddName, json);
  }

  daRC = dynallocUnallocDatasetByDDName(&daDDname, DYNALLOC_UNALLOC_FLAG_NONE,
                                        &daSysRC, &daSysRSN);
  if (daRC != RC_DYNALLOC_OK) {
    zowelog(NULL, LOG_COMP_DATASERVICE, ZOWE_LOG_DEBUG,
    		    "error: ds unalloc dsn=\'%44.44s\', member=\'%8.8s\', dd=\'%8.8s\',"
            " rc=%d sysRC=%d, sysRSN=0x%08X (update)\n",
            daDsn.name, daMember.name, daDDname.name, daRC, daSysRC, daSysRSN, "update");
  }
}

#endif /* __ZOWE_OS_ZOS */

#ifdef __ZOWE_OS_ZOS
/*
  The cache of open ACBs is shared by every request to the VSAM dataset service, and each request runs in its
  own subtask. The lock protects the hashtable and the inUse flag of its entries, and is never held while using
  an ACB or writing a response. An ACB, its RPL and its search argument are a cursor that must not be shared, so
  an entry is used by one request at a time: a request that finds the entry it needs in use is refused.
  OPEN and CLOSE must run in the same request task. Idle entries retain only EOF, never an open ACB.
 */

/* Returns the entry for the key claimed for the caller, or NULL if there is none or it is in use.
   *isBusy tells those two apart. */
static StatefulACB *claimStatefulACB(serveVSAMCache *cache, char *dsnUidPair, int *isBusy) {
  *isBusy = FALSE;
  pthread_mutex_lock(&cache->lock);
  StatefulACB *state = (StatefulACB *)htGet(cache->acbTable, dsnUidPair);
  if (state != NULL) {
    if (state->inUse) {
      state = NULL;
      *isBusy = TRUE;
    } else {
      state->inUse = TRUE;
    }
  }
  pthread_mutex_unlock(&cache->lock);
  return state;
}

static void releaseStatefulACB(serveVSAMCache *cache, StatefulACB *state) {
  pthread_mutex_lock(&cache->lock);
  state->inUse = FALSE;
  pthread_mutex_unlock(&cache->lock);
}

/* Adds a newly opened entry, claimed for the caller. Returns FALSE and adds nothing if another request
   added an entry for the same key while this one was opening its ACB. */
static int addStatefulACB(serveVSAMCache *cache, StatefulACB *state) {
  int added = FALSE;
  pthread_mutex_lock(&cache->lock);
  if (htGet(cache->acbTable, state->dsnUidPair) == NULL) {
    state->inUse = TRUE;
    htPut(cache->acbTable, state->dsnUidPair, state);
    added = TRUE;
  }
  pthread_mutex_unlock(&cache->lock);
  return added;
}

/* Takes an entry claimed by the caller out of the cache, after which nobody else can find it */
static void removeStatefulACB(serveVSAMCache *cache, StatefulACB *state) {
  pthread_mutex_lock(&cache->lock);
  htRemove(cache->acbTable, state->dsnUidPair);
  pthread_mutex_unlock(&cache->lock);
}

/* TODO: this has not yet been tested with real, live JSON */
static void updateVSAMDatasetWithJSON(HttpResponse *response, JsonObject *json, char *dsn, serveVSAMCache *cache) {
  JsonArray *recordArray = jsonObjectGetArray(json,"records");
  int recordCount = jsonArrayGetCount(recordArray);
  char *username = response->request->username;
  int maxRecordLength = 80;
  /*ACEE *newACEE;
  int impersonationBegan = startZOSImpersonation(username,&newACEE);
  if (!impersonationBegan) {
    respondWithError(response,HTTP_STATUS_INTERNAL_SERVER_ERROR,"Failed privilege check");
    endZOSImpersonation(&newACEE);
    return;
  }*/
  char dsnUidPair[44+8+1];
  memset(dsnUidPair, ' ', 44+8);
  dsnUidPair[44+8] = '\0'; /* the hashtable treats the key as a string */
  memcpy(dsnUidPair, dsn, 44);
  memcpy(dsnUidPair+44, username, 8);
  int isBusy = FALSE;
  StatefulACB *state = claimStatefulACB(cache, dsnUidPair, &isBusy);
  if (isBusy) {
    respondWithError(response, HTTP_STATUS_TOO_MANY_REQUESTS, "Dataset is in use by another request");
    return;
  }
  char *outACB = state ? state->acb : NULL;
  zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "htGet on \"%s\" returned 0x%0x\n", dsnUidPair, outACB);

  if (outACB == NULL) { /* TODO: openACB for output */
    /* TODO: open CSI to find relevant fields if ACB needs to be opened. */
    if (state != NULL) {
      releaseStatefulACB(cache, state);
    }
    respondWithError(response, HTTP_STATUS_BAD_REQUEST, "Dataset is not open for update");
    return;
  }
  RPLCommon *rpl = (RPLCommon *)(outACB+RPL_COMMON_OFFSET+8);
  maxRecordLength = rpl->bufLen;

  /* Time to check the JSON for errors while parsing it into a readable format */
  /* TODO: However you wish to format the JSON to easily be read later is your choice.  Below is an unfinished, theoretical approach. */
  for ( int i = 0; i < recordCount; i++) {
    Json *item = jsonArrayGetItem(recordArray,i);
    if (jsonIsString(item) == TRUE) {
      /* TODO: find and B64 decrypt the (key,record) pairs and write them as a block of chars */
      char *jsonString = jsonAsString(item); /* TODO: should be looking at a "str:str" or "str: str" value here? */
      int recordLength = strlen(jsonString); /* TODO: more correctly calculate the recordLength AND keyLength */
      if (recordLength > maxRecordLength) { /* TODO: check recordLength AND keyLength (rpl->keyLen for keyLength) */
        zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "Invalid record for dataset, recordLength=%d but max for dataset is %d\n",recordLength,maxRecordLength);
        char errorMessage[ERROR_MESSAGE_BUFFER_SIZE];
        snprintf(errorMessage, sizeof(errorMessage), "Record #%d with contents \"%s\" is longer than the max record length of %d", i+1, jsonString, maxRecordLength);
        releaseStatefulACB(cache, state);
        respondWithError(response, HTTP_STATUS_BAD_REQUEST,errorMessage);
        return;
      }
    } else {
      zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "Incorrectly formatted array!\n");
      char errorMessage[ERROR_MESSAGE_BUFFER_SIZE];
      snprintf(errorMessage, sizeof(errorMessage), "Array position %d is not a string, but must be for record updating",i);
      releaseStatefulACB(cache, state);
      respondWithError(response, HTTP_STATUS_BAD_REQUEST,errorMessage);
      return;
    }
  }
  /* Passed JSON check */

  /* TODO: parse all of the user request parms here.  Currently, the only planned one is "replace". */
  int update = 0;
  /* TODO: make sure RPL is correctly formatted.  If it is not, add a modRPL call similar to the one in respondWithVSAMDataset() */
  /* TODO: the only user parm we need to add to the RPL's list is RPL_OPTCD_UPD (replace) here */

  int recordsWritten = 0;
  int recordLength = 0;
  char *lastKey;
  char *tempRecord = safeMalloc(maxRecordLength, "Temporary Record Bufer"); /* TODO: does it make sense to SLHAlloc this instead? */
  for (int i = 0; i < recordCount; i++) {
    /* TODO: note that non-KSDS uses a pointer to the ? */
    /* TODO: get Key before storing */
    char *key = jsonArrayGetString(recordArray,i); /* TODO: get key AND record here */
    char *record; /* TODO: correctly parse the record, minding your decided format from the above loop. */
    /* TODO: point to the key, based on which type of dataset it is.  See pointByXXX functions in respondWithVSAMDataset() for example syntax */
    if (update) {
      getRecord(outACB, tempRecord, &recordLength); /* in VSAM, we need to GET for update before we can write over a record with a later PUT for update */
    }
    putRecord(outACB, record, recordLength);
    if (rpl->status) {
      zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "Error writing to dataset, rc=%02x%06x\n",rpl->status,rpl->feedback);
      respondWithError(response,HTTP_STATUS_INTERNAL_SERVER_ERROR,"Error writing to dataset");
      break;
    }
    recordsWritten++;
    lastKey = key; /* TODO: we are keeping this so the caller knows where we left off */
  }
  /*success!*/
  safeFree(tempRecord, maxRecordLength);
  releaseStatefulACB(cache, state);

  char successMessage[ERROR_MESSAGE_BUFFER_SIZE];
  snprintf(successMessage, sizeof(successMessage), "Updated dataset %s with %d records",dsn,recordsWritten); /* TODO: Note last key */
  respondWithError(response,HTTP_STATUS_OK,successMessage); /*why do we call it respondWithError if we can use successful messages too*/
  /*endZOSImpersonation(&newACEE);*/
}
#endif /* __ZOWE_OS_ZOS */

#ifndef NATIVE_CODEPAGE
#define NATIVE_CODEPAGE CCSID_EBCDIC_1047
#endif

/*
  Dataset only, no wildcards or pds members accepted - beware that this should be wrapped with authentication
 */
static int getVolserForDataset(const DatasetName *dataset, Volser *volser) {
  if (dataset == NULL){
    return -1;
  }
  int length = sizeof(dataset->value);

  char dsnNullTerm[45] = {0};
  memcpy(dsnNullTerm, dataset->value, sizeof(dataset->value));

  int lParenIndex = indexOf(dsnNullTerm, length, '(', 0);
  int asterixIndex = indexOf(dsnNullTerm, length, '*', 0);
  int dollarIndex = indexOf(dsnNullTerm, length, '$', 0);
  if (lParenIndex > -1 || asterixIndex > -1 || dollarIndex > -1){
    return -1;
  }
  csi_parmblock * __ptr32 returnParms = (csi_parmblock* __ptr32)safeMalloc31(sizeof(csi_parmblock),"CSI ParmBlock");
  EntryDataSet *entrySet = returnEntries(dsnNullTerm, defaultDatasetTypesAllowed,3, 0, defaultCSIFields, defaultCSIFieldCount, NULL, NULL, returnParms);
  
  EntryData *entry = entrySet->entries ? entrySet->entries[0] : NULL;
  int rc = -1;
  if (entry){
    char *fieldData = (char*)entry+sizeof(EntryData);
    unsigned short *fieldLengthArray = ((unsigned short *)((char*)entry+sizeof(EntryData)));
    char *fieldValueStart = (char*)entry+sizeof(EntryData)+defaultCSIFieldCount*sizeof(short);
    for (int j=0; j<defaultCSIFieldCount; j++){
      if (!strcmp(defaultCSIFields[j],"VOLSER  ") && fieldLengthArray[j]){
        memcpy(volser->value,fieldValueStart,6);
        rc = 0;
        break;
      }
      fieldValueStart += fieldLengthArray[j];
    }
  }

  for (int i = 0; i < entrySet->length; i++){
    EntryData *currentEntry = entrySet->entries[i];
    int fieldDataLength = currentEntry->data.fieldInfoHeader.totalLength;
    int entrySize = sizeof(EntryData)+fieldDataLength-4;
    safeFree((char*)(currentEntry),entrySize);
  }
  if (entrySet->entries != NULL) {
    safeFree((char*)(entrySet->entries),sizeof(EntryData*)*entrySet->size);
    entrySet->entries = NULL;
  }
  freeEntryDataSet(entrySet);
  safeFree31((char*)returnParms,sizeof(csi_parmblock));
  return rc;
}

static char getRecordLengthType(char *dscb){
  int posOffset = 44;
  int recfm = dscb[84 - posOffset];
  if ((recfm & 0xc0) == 0xc0){
    return 'U';
  }
  else if (recfm & 0x80){
    return 'F';
  }
  else if (recfm & 0x40){
    return 'V';
  }
}

static int getMaxRecordLength(char *dscb){
  int posOffset = 44;
  int lrecl = (dscb[88-posOffset] << 8) | dscb[89-posOffset];
  return lrecl;
}

void updateDataset(HttpResponse* response, char* absolutePath, int jsonMode) {
#ifdef __ZOWE_OS_ZOS
  if (jsonMode != TRUE) { /*TODO add support for updating files with raw bytes instead of JSON*/
    respondWithError(response, HTTP_STATUS_BAD_REQUEST,"Cannot update file without JSON formatted record request");
    return;
  }

  HttpRequest *request = response->request;
  char *forceParam =  getQueryParam(response->request, "force");
  bool force = (forceParam != NULL && !strcmp(forceParam,"true"));

  FileInfo info;
  int returnCode;
  int reasonCode;

  char *contentBody = response->request->contentBody;
  int bodyLength = strlen(contentBody);

  char *convertedBody = safeMalloc(bodyLength*4,"writeDatasetConvert");
  int conversionBufferLength = bodyLength*4;
  int translationLength;
  int outCCSID = NATIVE_CODEPAGE;

  returnCode = convertCharset(contentBody,
                              bodyLength,
                              CCSID_UTF_8,
                              CHARSET_OUTPUT_USE_BUFFER,
                              &convertedBody,
                              conversionBufferLength,
                              outCCSID,
                              NULL,
                              &translationLength,
                              &reasonCode);

  if(returnCode == 0) {  
    int blockSize = 0x10000;
    int maxBlockCount = (translationLength*4)/blockSize;
    if (!maxBlockCount){
      maxBlockCount = 0x10;
    }
    ShortLivedHeap *slh = makeShortLivedHeap(blockSize,maxBlockCount);
    char errorBuffer[2048];
    zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "UPDATE DATASET: before JSON parse dataLength=0x%x\n",bodyLength);
    Json *json = jsonParseUnterminatedString(slh, 
                                             convertedBody, translationLength,
                                             errorBuffer, sizeof(errorBuffer));
    if (json) {
      if (jsonIsObject(json)) {
        JsonObject *jsonObject = jsonAsObject(json);
        char *etag = jsonObjectGetString(jsonObject,"etag");
        if (!etag) {
          HttpHeader *etagHeader = getHeader(request, "etag");
          if (etagHeader) {
            etag = etagHeader->nativeValue;
          }
        }
        updateDatasetWithJSON(response, jsonObject, absolutePath, etag, force);
      } else{
        zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "*** INTERNAL ERROR *** message is JSON, but not an object\n");
      }
    }
    else {
      zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "UPDATE DATASET: body was not JSON!\n");
      respondWithError(response, HTTP_STATUS_BAD_REQUEST,"POST body could not be parsed as JSON format");      
    }
    SLHFree(slh);
  }
  else {
    respondWithError(response,HTTP_STATUS_INTERNAL_SERVER_ERROR,"Could not translate character set to EBCDIC");    
  }
  safeFree(convertedBody,conversionBufferLength);
#endif /* __ZOWE_OS_ZOS */
}

int deleteDatasetOrMember(HttpResponse* response, char* absolutePath, char* responseMessage, int* responseCode) {
#ifdef __ZOWE_OS_ZOS
  DatasetName datasetName;
  DatasetMemberName memberName;
  extractDatasetAndMemberName(absolutePath, &datasetName, &memberName);
  DynallocDatasetName daDatasetName;
  DynallocMemberName daMemberName;
  memcpy(daDatasetName.name, datasetName.value, sizeof(daDatasetName.name));
  memcpy(daMemberName.name, memberName.value, sizeof(daMemberName.name));
  DynallocDDName daDDName = {.name = "????????"};

  char CSIType = getCSIType(absolutePath);
  if (CSIType == '') {
    *responseCode = HTTP_STATUS_NOT_FOUND;
    sprintf(responseMessage, "Dataset or member does not exist \'%44.44s(%8.8s)\' "
                      "(%s)", daDatasetName.name, daMemberName.name, "r");
    return ERROR_DATASET_OR_MEMBER_NOT_EXIST;
  }
  if (isVsam(CSIType)) {
    *responseCode = HTTP_STATUS_BAD_REQUEST;
    sprintf(responseMessage, "VSAM dataset detected. Please use regular dataset route");
    return ERROR_VSAM_DATASET_DETECTED;
  }

  int daReturnCode = RC_DYNALLOC_OK, daSysReturnCode = 0, daSysReasonCode = 0;
  daReturnCode = dynallocAllocDataset(
              &daDatasetName,
              NULL,
              &daDDName,
              DYNALLOC_DISP_OLD,
              DYNALLOC_ALLOC_FLAG_NO_CONVERSION | DYNALLOC_ALLOC_FLAG_NO_MOUNT,
              &daSysReturnCode, &daSysReasonCode
              );
  
  if (daReturnCode != RC_DYNALLOC_OK) {
    zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG,
    		    "error: ds alloc dsn=\'%44.44s\', member=\'%8.8s\', dd=\'%8.8s\',"
            " rc=%d sysRC=%d, sysRSN=0x%08X (read)\n",
            daDatasetName.name, daMemberName.name, daDDName.name,
            daReturnCode, daSysReturnCode, daSysReasonCode);

    getDYNALLOCErrorCodeAndMsg(daReturnCode, daSysReturnCode,
                               daSysReasonCode, &daDatasetName, &daMemberName,
                               "r", responseMessage, responseCode);
    return ERROR_ALLOCATING_DATASET;
  }
  
  bool isMemberEmpty = IS_DAMEMBER_EMPTY(daMemberName);
  
  if (isMemberEmpty) {
    daReturnCode = dynallocUnallocDatasetByDDName2(&daDDName, DYNALLOC_UNALLOC_FLAG_NONE,
                                                   &daSysReturnCode, &daSysReasonCode,
                                                   TRUE /* Delete data set on deallocation */
                                                   ); 
    if (daReturnCode != RC_DYNALLOC_OK) {
      zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG,
    		      "error: ds alloc dsn=\'%44.44s\', member=\'%8.8s\', dd=\'%8.8s\',"
              " rc=%d sysRC=%d, sysRSN=0x%08X (read)\n",
              daDatasetName.name, daMemberName.name, daDDName.name,
              daReturnCode, daSysReturnCode, daSysReasonCode);

      getDYNALLOCErrorCodeAndMsg(daReturnCode, daSysReturnCode,
                                 daSysReasonCode, &daDatasetName, &daMemberName,
                                 "r", responseMessage, responseCode);
      return ERROR_DEALLOCATING_DATASET;
    }  
  }
  else {
    char dsNameNullTerm[DATASET_NAME_LEN + 1] = {0};
    memcpy(dsNameNullTerm, datasetName.value, sizeof(datasetName.value));
    
    char *dcb = openSAM(daDDName.name,      /* The data set must be opened by supplying a dd name */
                        OPEN_CLOSE_OUTPUT,  /* To delete a pds data set member, this option must be set */
                        FALSE,              /* Indicates that this data set is not QSAM */
                        0,                  /* Record format (zero if unknown) */
                        0,                  /* Record length (zero if unknown) */
                        0);                 /* Block size (zero if unknown) */
                      
    if (dcb == NULL) {
      *responseCode = HTTP_STATUS_INTERNAL_SERVER_ERROR;
      sprintf(responseMessage, "Data set could not be opened");
      return ERROR_OPENING_DATASET;
    }
    
    if (!memberExists(dsNameNullTerm, daMemberName)) {
      *responseCode = HTTP_STATUS_NOT_FOUND;
      sprintf(responseMessage, "Data set member does not exist");
      closeSAM(dcb, 0);
      daReturnCode = dynallocUnallocDatasetByDDName(&daDDName, DYNALLOC_UNALLOC_FLAG_NONE,
                                                    &daSysReturnCode, &daSysReasonCode); 
      return ERROR_DATASET_OR_MEMBER_NOT_EXIST;
    }

    char *belowMemberName = NULL;
    belowMemberName = malloc24(DATASET_MEMBER_NAME_LEN); /* This must be allocated below the line */
    
    if (belowMemberName == NULL) {
      *responseCode = HTTP_STATUS_INTERNAL_SERVER_ERROR;
      sprintf(responseMessage, "Could not allocate member name");
      closeSAM(dcb, 0);
      return ERROR_ALLOCATING_DATASET;
    }
    
    memset(belowMemberName, ' ', DATASET_MEMBER_NAME_LEN);
    memcpy(belowMemberName, memberName.value, DATASET_MEMBER_NAME_LEN);
    
    int stowReturnCode = 0, stowReasonCode = 0;  
    stowReturnCode = bpamDeleteMember(dcb, belowMemberName, &stowReasonCode);
    
    /* Free member name and dcb as they are no longer needed */
    free24(belowMemberName, DATASET_MEMBER_NAME_LEN);
    closeSAM(dcb, 0);
    
    daReturnCode = dynallocUnallocDatasetByDDName(&daDDName, DYNALLOC_UNALLOC_FLAG_NONE,
                                                  &daSysReturnCode, &daSysReasonCode); 
    
    if (stowReturnCode != 0) {
      zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG,
              "error: stowReturnCode=%d, stowReasonCode=%d\n",
              stowReturnCode, stowReasonCode);
      *responseCode = HTTP_STATUS_INTERNAL_SERVER_ERROR;
      sprintf(responseMessage, "Member %8.8s could not be deleted\n", daMemberName.name);
      return ERROR_DELETING_DATASET_OR_MEMBER;
    }

    if (daReturnCode != RC_DYNALLOC_OK) {
      zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG,
    		      "error: ds alloc dsn=\'%44.44s\', member=\'%8.8s\', dd=\'%8.8s\',"
              " rc=%d sysRC=%d, sysRSN=0x%08X (read)\n",
              daDatasetName.name, daMemberName.name, daDDName.name,
              daReturnCode, daSysReturnCode, daSysReasonCode);

      getDYNALLOCErrorCodeAndMsg(daReturnCode, daSysReturnCode,
                                 daSysReasonCode, &daDatasetName, &daMemberName,
                                 "r", responseMessage, responseCode);
      return ERROR_ALLOCATING_DATASET;
    }
  }

  if (isMemberEmpty) {
    char* dsName;
    dsName = absolutePath+3;
    dsName[strlen(dsName) - 1] = '\0';
    sprintf(responseMessage, "Data set %s was deleted successfully", dsName);
  }
  else {
    sprintf(responseMessage, "Data set member %8.8s was deleted successfully", daMemberName.name);
  }
  return 0;
  
#endif /* __ZOWE_OS_ZOS */
}

void deleteDatasetFromRequest(HttpResponse* response, char* absolutePath) {
#ifdef __ZOWE_OS_ZOS
  HttpRequest *request = response->request;
  if (!isDatasetPathValid(absolutePath)) {
    respondWithError(response, HTTP_STATUS_BAD_REQUEST, "Invalid dataset name");
    return;
  }

  char responseMessage[100];
  int responseCode = 0;

  int rc = deleteDatasetOrMember(response, absolutePath, responseMessage, &responseCode);
  if(rc >= 0) {
    jsonPrinter *p = respondWithJsonPrinter(response);
    setResponseStatus(response, 200, "OK");
    setDefaultJSONRESTHeaders(response);

    writeHeader(response);

    jsonStart(p);
    jsonAddString(p, "msg", responseMessage);
    jsonEnd(p);
 
    finishResponse(response);
  } else {
    respondWithError(response, responseCode, responseMessage);
  }
#endif /* __ZOWE_OS_ZOS */
}

bool memberExists(char* dsName, DynallocMemberName daMemberName) {
  bool found = false;
  StringList *memberList = getPDSMembers(dsName);
  int memberCount = stringListLength(memberList);
  if (memberCount > 0){
    StringListElt *stringElement = firstStringListElt(memberList);
    for (int i = 0; i < memberCount; i++){
      char *memName = stringElement->string;
      char dest[9];
      strncpy(dest, daMemberName.name, 8);
      dest[8] = '\0';
      if (strcmp(memName, dest) == 0) {
        found = true;
      }
      stringElement = stringElement->next;
    }
  }
  SLHFree(memberList->slh);
  return found;
}

bool isVsam(char CSIType) {
  int index = indexOf(vsamCSITypes, strlen(vsamCSITypes), CSIType, 0);
  if (index == -1) {
    return false;
  } else {
    return true;
  }
}

char getCSIType(char* absolutePath) {
  char *typesArg = defaultDatasetTypesAllowed;
  int datasetTypeCount = (typesArg == NULL) ? 3 : strlen(typesArg);
  int workAreaSizeArg = 0;
  int fieldCount = defaultCSIFieldCount;
  char **csiFields = defaultCSIFields;

  csi_parmblock * __ptr32 returnParms = (csi_parmblock* __ptr32)safeMalloc31(sizeof(csi_parmblock),"CSI ParmBlock");

  DatasetName datasetName;
  DatasetMemberName memberName;
  extractDatasetAndMemberName(absolutePath, &datasetName, &memberName);

  char dsNameNullTerm[DATASET_NAME_LEN + 1] = {0};
  memcpy(dsNameNullTerm, datasetName.value, sizeof(datasetName.value));

  EntryDataSet *entrySet = returnEntries(dsNameNullTerm, typesArg, datasetTypeCount, 
                                         workAreaSizeArg, csiFields, fieldCount, 
                                         NULL, NULL, returnParms);

  char type = '';
  if (entrySet->length == 1) {
    type = entrySet->entries[0]->type;
  } else if (entrySet->length == 0) {
    zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "No entries for the dataset name found");
  } else {
    zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "More than one entry found for dataset name");
  }

  freeEntryDataSet(entrySet);
  safeFree31((char*)returnParms, sizeof(csi_parmblock));
  return type;
}

void deleteVSAMDataset(HttpResponse* response, char* absolutePath) {
#ifdef __ZOWE_OS_ZOS
  HttpRequest *request = response->request;
  
  if (!isDatasetPathValid(absolutePath)) {
    respondWithError(response, HTTP_STATUS_BAD_REQUEST, "Invalid dataset name");
    return;
  }
  char CSIType = getCSIType(absolutePath);

  if (CSIType == '') {
    respondWithError(response, HTTP_STATUS_NOT_FOUND, "Dataset not found");
    return;
  }

  if (!isVsam(CSIType)) {
    respondWithError(response, HTTP_STATUS_BAD_REQUEST,
                     "Non VSAM dataset detected. Please use regular dataset route");
    return;
  }

  char* dsName;
  dsName = absolutePath+3;
  dsName[strlen(dsName) - 1] = '\0';
  for (int i = 0; i < strlen(dsName); i++) {
    if (isalpha(dsName[i])) {
      dsName[i] = toupper(dsName[i]);
    }
  }
    
  int rc = deleteCluster(dsName);
  char responseMessage[128];

  if (rc == 0) {
    snprintf(responseMessage, sizeof(responseMessage), "VSAM dataset %s was successfully deleted", dsName);
    jsonPrinter *p = respondWithJsonPrinter(response);
    setResponseStatus(response, 200, "OK");
    setDefaultJSONRESTHeaders(response);
    writeHeader(response);
    jsonStart(p);
    jsonAddString(p, "msg", responseMessage);
    jsonEnd(p);

    finishResponse(response);  
  } else {
    snprintf(responseMessage, sizeof(responseMessage), "Invalid VSAM delete with IDCAMS with return code: %d", rc);
    jsonPrinter *p = respondWithJsonPrinter(response);
    setResponseStatus(response, 403, "Forbidden");
    setDefaultJSONRESTHeaders(response);
    writeHeader(response);
    jsonStart(p);
    jsonAddString(p, "msg", responseMessage);
    jsonEnd(p);

    finishResponse(response);  
      
  }


#endif /* __ZOWE_OS_ZOS */
}


void updateVSAMDataset(HttpResponse* response, char* absolutePath, serveVSAMCache *cache, int jsonMode) {
#ifdef __ZOWE_OS_ZOS
  if (jsonMode != TRUE) {
    respondWithError(response, HTTP_STATUS_BAD_REQUEST,"Cannot update file without JSON formatted record request");
    return;
  }

  HttpRequest *request = response->request;

  int returnCode;
  int reasonCode;

  char *contentBody = response->request->contentBody;
  int bodyLength = strlen(contentBody);

  char *convertedBody = safeMalloc(bodyLength*4,"writeDatasetConvert");
  int conversionBufferLength = bodyLength*4;
  int translationLength;
  int outCCSID = NATIVE_CODEPAGE;

  returnCode = convertCharset(contentBody,
                              bodyLength,
                              CCSID_UTF_8,
                              CHARSET_OUTPUT_USE_BUFFER,
                              &convertedBody,
                              conversionBufferLength,
                              outCCSID,
                              NULL,
                              &translationLength,
                              &reasonCode);

  if(returnCode == 0) {

    ShortLivedHeap *slh = makeShortLivedHeap(0x10000,0x10);
    char errorBuffer[2048];
    zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "UPDATE DATASET: before JSON parse dataLength=0x%x\n",bodyLength);
    Json *json = jsonParseUnterminatedString(slh,
                                             convertedBody, translationLength,
                                             errorBuffer, sizeof(errorBuffer));
    if (json) {
      if (jsonIsObject(json)){
        updateVSAMDatasetWithJSON(response, jsonAsObject(json), absolutePath, cache);
      } else{
        zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "*** INTERNAL ERROR *** message is JSON, but not an object\n");
      }
    }
    else {
      zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "UPDATE DATASET: body was not JSON!\n");
      respondWithError(response, HTTP_STATUS_BAD_REQUEST,"POST body could not be parsed as JSON format");
    }
    SLHFree(slh);
  } else {
    respondWithError(response,HTTP_STATUS_INTERNAL_SERVER_ERROR,"Could not translate character set to EBCDIC");
  }
  safeFree(convertedBody,conversionBufferLength);
#endif /* __ZOWE_OS_ZOS */
}

/*
  write = openSAM(name,OPEN_CLOSE_OUTPUT,TRUE,recfm,lrecl,blksize);
  read = openSAM(name,OPEN_CLOSE_INPUT,TRUE,recfm,lrecl,blksize);

 */

static void respondWithDatasetInternal(HttpResponse* response,
                                       const char *datasetPath,
                                       const DatasetName *dsn,
                                       const DDName *ddName) {
#ifdef __ZOWE_OS_ZOS
  HttpRequest *request = response->request;

  char ddPath[16];
  snprintf(ddPath, sizeof(ddPath), "DD:%8.8s", ddName->value);

  int lrecl = getLreclOrRespondError(response, dsn, ddPath);
  if (!lrecl) {
    return;
  }

  jsonPrinter *jPrinter = respondWithJsonPrinter(response);
  setResponseStatus(response, 200, "OK");
  setDefaultJSONRESTHeaders(response);

  writeHeader(response);

  if (lrecl){
    zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "Streaming data for %s\n", datasetPath);

    jsonStart(jPrinter);
    int status = streamDataset(ddPath, lrecl, jPrinter);
    jsonEnd(jPrinter);
  }
  finishResponse(response);
#endif /* __ZOWE_OS_ZOS */
}

void respondWithDataset(HttpResponse* response, char* absolutePath, int jsonMode) {
  HttpRequest *request = response->request;

  if (!isDatasetPathValid(absolutePath)) {
    respondWithError(response, HTTP_STATUS_BAD_REQUEST, "Invalid dataset name");
    return;
  }

  DatasetName dsn;
  DatasetMemberName memberName;
  extractDatasetAndMemberName(absolutePath, &dsn, &memberName);

  DynallocDatasetName daDsn;
  DynallocMemberName daMember;
  memcpy(daDsn.name, dsn.value, sizeof(daDsn.name));
  memcpy(daMember.name, memberName.value, sizeof(daMember.name));
  DynallocDDName daDDname = {.name = "????????"};

  int daRC = RC_DYNALLOC_OK, daSysRC = 0, daSysRSN = 0;
  daRC = dynallocAllocDataset(
      &daDsn,
      IS_DAMEMBER_EMPTY(daMember) ? NULL : &daMember,
      &daDDname,
      DYNALLOC_DISP_SHR,
      DYNALLOC_ALLOC_FLAG_NO_CONVERSION | DYNALLOC_ALLOC_FLAG_NO_MOUNT,
      &daSysRC, &daSysRSN
  );

  if (daRC != RC_DYNALLOC_OK) {
    zowelog(NULL, LOG_COMP_DATASERVICE, ZOWE_LOG_DEBUG,
    		    "error: ds alloc dsn=\'%44.44s\', member=\'%8.8s\', dd=\'%8.8s\',"
            " rc=%d sysRC=%d, sysRSN=0x%08X (read)\n",
            daDsn.name, daMember.name, daDDname.name, daRC, daSysRC, daSysRSN);

    char responseMessage[100];
    int responseCode = 0;

    getDYNALLOCErrorCodeAndMsg(daRC, daSysRC, daSysRSN,
                             &daDsn, &daMember, "r", responseMessage, &responseCode);
    respondWithMessage(response, responseCode, responseMessage);
    return;
  }

  zowelog(NULL, LOG_COMP_DATASERVICE, ZOWE_LOG_DEBUG,
          "debug: reading dsn=\'%44.44s\', member=\'%8.8s\', dd=\'%8.8s\'\n",
          daDsn.name, daMember.name, daDDname.name);

  DDName ddName;
  memcpy(&ddName.value, &daDDname.name, sizeof(ddName.value));
  respondWithDatasetInternal(response, absolutePath, &dsn, &ddName);

  daRC = dynallocUnallocDatasetByDDName(&daDDname, DYNALLOC_UNALLOC_FLAG_NONE,
                                        &daSysRC, &daSysRSN);
  if (daRC != RC_DYNALLOC_OK) {
    zowelog(NULL, LOG_COMP_DATASERVICE, ZOWE_LOG_DEBUG,
            "error: ds unalloc dsn=\'%44.44s\', member=\'%8.8s\', dd=\'%8.8s\',"
            " rc=%d sysRC=%d, sysRSN=0x%08X (read)\n",
            daDsn.name, daMember.name, daDDname.name, daRC, daSysRC, daSysRSN, "read");
  }
}

#define CSI_VSAMTYPE_KSDS  0x8000
#define CSI_VSAMTYPE_RRDS  0x0200
#define CSI_VSAMTYPE_LDS   0x0004
#define CSI_VSAMTYPE_VRRDS 0x0001
#define CSI_VSAMTYPE_CLOER 0x0020 /* Error on last close - stats may be inaccurate */

#ifdef __ZOWE_OS_ZOS
/* Called only by the request that opened the ACB, before publishing an EOF entry. */
static int closeVSAMRead(StatefulACB *state, const char *ddname, int keyLen) {
  zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG,
          "VSAM read cleanup: closing ACB=%p DD='%8.8s'\n", state->acb, ddname);
  int closeRC = closeACB(state->acb, ACB_MODE_INPUT);
  state->acb = NULL;
  zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG,
          "VSAM read cleanup: CLOSE returned rc=%d DD='%8.8s'\n", closeRC, ddname);
  if (state->type == VSAM_TYPE_KSDS) {
    safeFree(state->argPtr.key, keyLen+1);
    state->argPtr.key = NULL;
  }
  DynallocDDName daDDName;
  memcpy(daDDName.name, ddname, sizeof(daDDName.name));
  int daSysRC = 0, daSysRSN = 0;
  int daRC = dynallocUnallocDatasetByDDName(&daDDName, DYNALLOC_UNALLOC_FLAG_NONE,
                                          &daSysRC, &daSysRSN);
  zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG,
          "VSAM read cleanup: unallocation returned DD='%8.8s' rc=%d sysRC=%d sysRSN=0x%08X\n",
          daDDName.name, daRC, daSysRC, daSysRSN);
  return closeRC == 0 && daRC == RC_DYNALLOC_OK;
}
#endif

/* In development - this is hardcoded for now */
void respondWithVSAMDataset(HttpResponse* response, char* absolutePath, serveVSAMCache *cache, int jsonMode) {
#ifdef __ZOWE_OS_ZOS
  zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "begin %s\n", __FUNCTION__);
  HttpRequest *request = response->request;

  HttpRequestParam *closeParam = getCheckedParam(request,"closeAfter");
  char *closeArg = (closeParam ? closeParam->stringValue : NULL);
  int closeAfter = (closeArg != NULL && !strcmp(closeArg,"true"));

  int returnCode;
  int reasonCode;
  char dsn[45] = "";
  int rplParms = 0;
  memcpy(dsn, absolutePath, 44);
  if (strlen(absolutePath) <= 44) {
    memset(dsn + strlen(absolutePath), ' ', 44 - strlen(absolutePath));
    dsn[44] = 0;
  } else {
    zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "DSN of size %d is too large.\n", strlen(absolutePath));
    respondWithError(response, HTTP_STATUS_BAD_REQUEST, "Dataset Name must be 44 bytes of less");
    return;
  }
  char *username = response->request->username;

  int          maxRecords = 0;
  int          maxBytes = 0;
  /* TODO: parse out the parms from the HttpRequest* request */

  unsigned int vsamType       = 0;
  unsigned int ciSize         = 0;
  unsigned int maxlrecl       = 0;
  unsigned int maxbuffer      = 0;
  unsigned int keyLoc         = 0;
  unsigned int keyLen         = 0;
  char         dsnCluster[45] = "";
  char         dsnData[45]    = "";

  /* TODO: We should not need to do this on every call - only if the ACB needs to be opened */
  /* TODO: How to access the CSI in cases where the entry is archived? Is this possible? */
  csi_parmblock * __ptr32 returnParms = (csi_parmblock* __ptr32)safeMalloc31(sizeof(csi_parmblock),"CSI ParmBlock");
  EntryDataSet *entrySet = returnEntries(dsn, clusterTypesAllowed, clusterTypesCount, 0, defaultVSAMCSIFields, defaultVSAMCSIFieldCount, NULL, NULL, returnParms);
  if (entrySet->length > 0){
    EntryData *entry = entrySet->entries[0];
    if (entry->type == 'I') { /* TODO: how do we want to handle INDEX datasets?  Some editors use */
      /* TODO: free the entire entrySet, then call CSI again */
    }
    if (entry->type == 'C') {
      unsigned short *fieldLengthArray = ((unsigned short *)((char*)entry+sizeof(EntryData)));
      char *fieldValueStart = (char*)entry+sizeof(EntryData)+defaultVSAMCSIFieldCount*sizeof(short);
      for (int j=0; j<defaultVSAMCSIFieldCount; j++){
        /* zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "j = %d: '%s' (%d)\n", j, defaultVSAMCSIFields[j], fieldLengthArray[j]); */
        if (!strcmp(defaultVSAMCSIFields[j],"ASSOC   ") && fieldLengthArray[j]){
          zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "DATA     = '%44.44s' [%c]\n", fieldValueStart+1, *fieldValueStart);
          memcpy(dsnData,fieldValueStart+1,44);
          /* Is there a use to storing the index component, located here in the case of KSDS? */
          break;
        }
        fieldValueStart += fieldLengthArray[j];
      }
      freeEntryDataSet(entrySet);

      /* Replace the owned result so the final cleanup frees the DATA lookup,
         not the cluster result that was just freed. */
      entrySet = returnEntries(dsnData, clusterTypesAllowed, clusterTypesCount, 0, defaultVSAMCSIFields, defaultVSAMCSIFieldCount, NULL, NULL, returnParms);
      if (entrySet->length == 0) {
        freeEntryDataSet(entrySet);
        safeFree31((char*)returnParms,sizeof(csi_parmblock));
        respondWithError(response, HTTP_STATUS_BAD_REQUEST,"Not Found in Catalog");
        return;
      }
      entry = entrySet->entries[0];
    }
    if (entry->type != 'D') {
      freeEntryDataSet(entrySet);
      safeFree31((char*)returnParms,sizeof(csi_parmblock));
      respondWithError(response, HTTP_STATUS_BAD_REQUEST,"Not Found in Catalog");
      return;
    }

    if (entry->type == 'D') {
      memcpy(dsnData, entry->name, 44);
      unsigned short *fieldLengthArray = ((unsigned short *)((char*)entry+sizeof(EntryData)));
      char *fieldValueStart = (char*)entry+sizeof(EntryData)+defaultVSAMCSIFieldCount*sizeof(short);
      for (int j=0; j<defaultVSAMCSIFieldCount; j++){
        zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "j = %d: '%s' (%d)\n", j, defaultVSAMCSIFields[j], fieldLengthArray[j]);
        if (!strcmp(defaultVSAMCSIFields[j],"VSAMTYPE") && fieldLengthArray[j]){
          memcpy(&vsamType,fieldValueStart,2);
          vsamType >>= (sizeof(int) * 8 - 16);  /* in case of weird int sizes */
        }
        if (!strcmp(defaultVSAMCSIFields[j],"ASSOC   ") && fieldLengthArray[j]){
          zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "CLUSTER  = '%44.44s' [%c]\n", fieldValueStart+1, *fieldValueStart);
          memcpy(dsnCluster,fieldValueStart+1,44);
        }
        if (!strcmp(defaultVSAMCSIFields[j],"AMDCIREC") && fieldLengthArray[j]){
          memcpy(&ciSize,fieldValueStart,4);
          ciSize >>= (sizeof(int) * 8 - 32);  /* in case of weird int sizes */
          memcpy(&maxlrecl,fieldValueStart+4,4);
          maxlrecl >>= (sizeof(int) * 8 - 32);  /* in case of weird int sizes */
        }
        if (!strcmp(defaultVSAMCSIFields[j],"AMDKEY  ") && fieldLengthArray[j]){
          memcpy(&keyLoc,fieldValueStart,2);
          keyLoc >>= (sizeof(int) * 8 - 16);  /* in case of weird int sizes */
          memcpy(&keyLen,fieldValueStart+2,2);
          keyLen >>= (sizeof(int) * 8 - 16);  /* in case of weird int sizes */
        }
        fieldValueStart += fieldLengthArray[j];
      }
    }
  } else {
    freeEntryDataSet(entrySet);
    safeFree31((char*)returnParms,sizeof(csi_parmblock));
    zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "Catalog Entry not found for \"%s\"\n", dsn);
    respondWithError(response, HTTP_STATUS_BAD_REQUEST,"Not Found in Catalog");
    return;
  } /* end Catalog Search */
  zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "vsamType = 0x%0x, ciSize = %d, maxlrecl = %d, keyLoc = %d, keyLen = %d\n", vsamType, ciSize, maxlrecl, keyLoc, keyLen);

  freeEntryDataSet(entrySet);
  safeFree31((char*)returnParms,sizeof(csi_parmblock));

  char *dsnUidPair = safeMalloc(44+8+1, "DSN,UID Pair Entry");  /* becomes the key owned by the StatefulACB if one is added below */
  memset(dsnUidPair, ' ', 44+8);
  dsnUidPair[44+8] = '\0';
  memcpy(dsnUidPair, dsnData, 44);
  memcpy(dsnUidPair+44, username, 8);
  int isBusy = FALSE;
  StatefulACB *state = claimStatefulACB(cache, dsnUidPair, &isBusy);
  if (isBusy) {
    safeFree(dsnUidPair, 44+8+1);
    respondWithError(response, HTTP_STATUS_TOO_MANY_REQUESTS, "Dataset is in use by another request");
    return;
  }
  if (state != NULL) {
    /* A completed read retains only EOF. Never reuse or close an ACB from
       another request task. closeAfter clears the logical cursor. */
    safeFree(dsnUidPair, 44+8+1);
    jsonPrinter *jPrinter = respondWithJsonPrinter(response);
    setResponseStatus(response, 200, "OK");
    setDefaultJSONRESTHeaders(response);
    writeHeader(response);
    jsonStart(jPrinter);
    jsonStartArray(jPrinter, "records");
    jsonEndArray(jPrinter);
    jsonEnd(jPrinter);
    if (closeAfter) {
      removeStatefulACB(cache, state);
      safeFree(state->dsnUidPair, 44+8+1);
      safeFree((char*)state, sizeof(StatefulACB));
    } else {
      releaseStatefulACB(cache, state);
    }
    finishResponse(response);
    return;
  }

  char *inACB = NULL;
  void *argPtr = NULL;
  char ddname[9] = "MVD00000";
  { /* need to open an ACB */
    zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "about to dynalloc a DD to %s\n", dsn);
    DynallocInputParms inputParms;
    memcpy(inputParms.dsName, dsn, DATASET_NAME_LEN);
    memcpy(inputParms.ddName, "MVD00000", DD_NAME_LEN);
    inputParms.disposition = DISP_SHARE;
    returnCode = dynallocDataset(&inputParms, &reasonCode);

    int ddNumber = 1;
    while (reasonCode==0x4100000 && ddNumber < 100000) {
      sprintf(inputParms.ddName, "MVD%05d", ddNumber);
      sprintf(ddname, "MVD%05d", ddNumber);
      returnCode = dynallocDataset(&inputParms, &reasonCode);
      ddNumber++;
    }
    if (returnCode) {
      zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "Dynalloc RC = %d, reasonCode = %x\n", returnCode, reasonCode);
      safeFree(dsnUidPair, 44+8+1);
      respondWithError(response, HTTP_STATUS_INTERNAL_SERVER_ERROR, "Unable to allocate a DD for ACB");
      return;
    }

    int macrfParms = 0;
    maxbuffer = maxlrecl;
    state = (StatefulACB *)safeMalloc(sizeof(StatefulACB), "Stateful ACB Entry");
    state->dsnUidPair = dsnUidPair;
    if (vsamType & CSI_VSAMTYPE_KSDS) {
      macrfParms = ACB_MACRF_KEY | ACB_MACRF_SEQ | ACB_MACRF_IN;
      rplParms = RPL_OPTCD_KEY | RPL_OPTCD_SEQ;
      state->type = VSAM_TYPE_KSDS;
    } else if (vsamType & (CSI_VSAMTYPE_RRDS | CSI_VSAMTYPE_VRRDS)) {
      macrfParms = ACB_MACRF_SEQ | ACB_MACRF_IN;
      rplParms = RPL_OPTCD_KEY | RPL_OPTCD_SEQ;
      state->type = VSAM_TYPE_RRDS;
    } else if (vsamType & CSI_VSAMTYPE_LDS) {
      macrfParms = ACB_MACRF_CNV | ACB_MACRF_SEQ | ACB_MACRF_IN;
      rplParms = RPL_OPTCD_CNV | RPL_OPTCD_SEQ;
      state->type = VSAM_TYPE_LDS;
      maxbuffer = ciSize;
    } else { /* assume ESDS otherwise */
      macrfParms = ACB_MACRF_ADR | ACB_MACRF_SEQ | ACB_MACRF_IN;
      rplParms = RPL_OPTCD_ADR | RPL_OPTCD_SEQ;
      state->type = VSAM_TYPE_ESDS;
    }
    inACB = openACB(ddname, ACB_MODE_INPUT, macrfParms, 0, rplParms, maxlrecl, maxbuffer);
    ACBCommon *openedACB = inACB ? (ACBCommon *)(inACB+ACB_COMMON_OFFSET+8) : NULL;
    /* openACB returns its allocated block even when OPEN fails. Check ACBOPEN
       before caching it or issuing POINT/GET through its interface routine. */
    if (openedACB == NULL || !(openedACB->openFlags & 0x10)) {
      char errorMessage[ERROR_MESSAGE_BUFFER_SIZE];
      if (openedACB != NULL) {
        snprintf(errorMessage, sizeof(errorMessage),
                 "VSAM OPEN failed for DD '%8.8s': ACBERFLG=0x%02X",
                 ddname, (unsigned char)openedACB->erFlags);
        /* OPEN did not establish a connection, so free the allocation without CLOSE. */
        RPLCommon *unopenedRPL = (RPLCommon *)(inACB+RPL_COMMON_OFFSET+8);
        int acbSize = openedACB->acbLen + unopenedRPL->rplLen + 8;
        safeFree31(inACB, acbSize);
      } else {
        snprintf(errorMessage, sizeof(errorMessage), "ACB Not Opened");
      }
      zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "%s\n", errorMessage);
      DynallocDDName daDDName;
      memcpy(daDDName.name, ddname, sizeof(daDDName.name));
      int daSysRC = 0;
      int daSysRSN = 0;
      int daRC = dynallocUnallocDatasetByDDName(&daDDName, DYNALLOC_UNALLOC_FLAG_NONE,
                                               &daSysRC, &daSysRSN);
      if (daRC != RC_DYNALLOC_OK) {
        zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG,
                "Unable to unallocate DD '%8.8s' after failed VSAM OPEN: rc=%d sysRC=%d sysRSN=0x%08X\n",
                daDDName.name, daRC, daSysRC, daSysRSN);
      }
      safeFree(dsnUidPair, 44+8+1);
      safeFree((char*)state, sizeof(StatefulACB));
      respondWithError(response, HTTP_STATUS_INTERNAL_SERVER_ERROR, errorMessage);
      return;
    }
    zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG,
            "VSAM OPEN returned: DD='%8.8s' ACB=%p openFlags=0x%02X erFlags=0x%02X interface=0x%08X\n",
            ddname, inACB, (unsigned char)openedACB->openFlags,
            (unsigned char)openedACB->erFlags, openedACB->interRoutPoint);
    /* TODO: if the user submits a start key parm, enter it in the point function calls below */
    state->acb = inACB;
    switch (state->type) {
      case VSAM_TYPE_KSDS:
        state->argPtr.key = (char *)safeMalloc(keyLen+1, "Stateful ACB Key Buffer");
        memset(state->argPtr.key, 0, keyLen+1);
        argPtr = state->argPtr.key;
        /* returnCode = pointByKey(inACB, (char *)argPtr, keyLen); TODO: add only when the user provides a known key */
        break;
      case VSAM_TYPE_ESDS:
        state->argPtr.rba = 0;
        argPtr = &(state->argPtr.rba);
        returnCode = pointByRBA(inACB, argPtr);
        break;
      case VSAM_TYPE_LDS:
        state->argPtr.ci = 0;
        argPtr = &(state->argPtr.ci);
        returnCode = pointByCI(inACB, argPtr);
        break;
      case VSAM_TYPE_RRDS:
        state->argPtr.record = 1;
        argPtr = &(state->argPtr.record);
        returnCode = pointByRecord(inACB, argPtr);
        break;
    }

    if (returnCode) {
      zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "point failed with RC = %08x\n", returnCode);
      closeVSAMRead(state, ddname, keyLen);
      safeFree(dsnUidPair, 44+8+1);
      safeFree((char*)state, sizeof(StatefulACB));
      respondWithError(response, HTTP_STATUS_INTERNAL_SERVER_ERROR, "Could not POINT to the designated search argument.");
      return;
    }
    if (!addStatefulACB(cache, state)) {
      /* a request for the same dataset and user opened an ACB at the same time and was cached first */
      zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG,
              "Concurrent VSAM open cleanup: closing ACB=%p DD='%8.8s'\n", inACB, ddname);
      int closeRC = closeACB(inACB,ACB_MODE_INPUT);
      zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG,
              "Concurrent VSAM open cleanup: CLOSE returned rc=%d DD='%8.8s'\n", closeRC, ddname);
      DynallocDDName daDDName;
      memcpy(daDDName.name, ddname, sizeof(daDDName.name));
      int daSysRC = 0;
      int daSysRSN = 0;
      zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG,
              "Concurrent VSAM open cleanup: unallocating DD='%8.8s'\n", daDDName.name);
      int daRC = dynallocUnallocDatasetByDDName(&daDDName, DYNALLOC_UNALLOC_FLAG_NONE,
                                               &daSysRC, &daSysRSN);
      zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG,
              "Concurrent VSAM open cleanup: unallocation returned DD='%8.8s' rc=%d sysRC=%d sysRSN=0x%08X\n",
              daDDName.name, daRC, daSysRC, daSysRSN);
      if (daRC != RC_DYNALLOC_OK) {
        zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG,
                "Unable to unallocate DD '%8.8s' after concurrent VSAM open: rc=%d sysRC=%d sysRSN=0x%08X\n",
                daDDName.name, daRC, daSysRC, daSysRSN);
      }
      if (state->type == VSAM_TYPE_KSDS) {
        safeFree(state->argPtr.key, keyLen+1);
      }
      safeFree(dsnUidPair, 44+8+1);
      safeFree((char*)state,sizeof(StatefulACB));
      respondWithError(response, HTTP_STATUS_TOO_MANY_REQUESTS, "Dataset is in use by another request");
      return;
    }
  } /* end Open */

  RPLCommon *inRPL = (RPLCommon *) (inACB+RPL_COMMON_OFFSET+8);
  /* TODO: if the user submits a backwards parm, this is where it should be added to rplParms RPL_OPTCD_BWD here */
  modRPL(inACB, inRPL->rplType, inRPL->keyLen, inRPL->workArea, inRPL->arg,
         rplParms, inRPL->optcd2, inRPL->nextRPL, inRPL->recLen, inRPL->bufLen);

  jsonPrinter *jPrinter = respondWithJsonPrinter(response);
  setResponseStatus(response, 200, "OK");
  setDefaultJSONRESTHeaders(response); 

  writeHeader(response);

  zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "Streaming data for %s\n", absolutePath);
  jsonStart(jPrinter);
  /* TODO: if the user submits parms that limit the length of the returned data, modifying the below maxRecords or maxBytes will be needed */
  returnCode = streamVSAMDataset(response, inACB, maxlrecl, maxRecords, maxBytes, keyLoc, keyLen, jPrinter);
  zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "Dataset bytesRead = %d\n", returnCode);
  jsonEnd(jPrinter);
  dumpbuffer((char *)state, sizeof(StatefulACB));

  /* The current reader runs to EOF (pagination is not implemented). Keep only
     that logical position; VSAM resources must not outlive their opening task. */
  int atEOF = inRPL->status && (inRPL->feedback & 0xFF) == 0x04;
  int cleanupOK = closeVSAMRead(state, ddname, keyLen);
  if (closeAfter || !atEOF || !cleanupOK) {
    removeStatefulACB(cache, state);
    safeFree(state->dsnUidPair, 44+8+1);
    safeFree((char*)state,sizeof(StatefulACB));
  } else {
    releaseStatefulACB(cache, state);
  }
  finishResponse(response);

#endif /* __ZOWE_OS_ZOS */
}

int decodePercentByte(char *inString, int inLength, char *outString, int *outStringLength) {
  int outPos = 0;
  for (int i = 0; i < inLength; i++) {
    if (inString[i] == '%') {
      if (i >= inLength-2) {
        zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "Error: Percent seen without following 2 hex characters for '%s'\n",inString);
        return 2;
      }
      char hex[3];
      hex[2] = '\0';
      strncpy(hex,&inString[i+1],2);
      char hexChar = (char)(0xff & strtol(hex,NULL,16));
      memcpy(&outString[outPos],&hexChar,1);
      //outString[outPos] = hexChar;
      outPos++;
      i = i+2;
    }
    else {
      outString[outPos] = inString[i];
      outPos++;
    }
  }
  outString[outPos] = '\0';
  *outStringLength = outPos;
  return 0;
}

void getDatasetAttributes(JsonBuffer *buffer, char** organization, char** space, int* prime, int* secnd, int* maxRecordLen, int* totalBlockSize, char** recordLength, bool* isBlocked, bool* isPDSE) {
  ShortLivedHeap *slh = makeShortLivedHeap(0x10000,0x10);
  char errorBuffer[2048];
  Json *json = jsonParseUnterminatedString(slh,
                                             buffer->data, buffer->len,
                                             errorBuffer, sizeof(errorBuffer));

  if (json) {
    if (jsonIsObject(json)){
      JsonObject *jsonObject = jsonAsObject(json);
      //Get array of datasets
      JsonArray *datasetArray = jsonObjectGetArray(jsonObject,"datasets");
      int i = 0;
      Json *element = jsonArrayGetItem(datasetArray,i);
      if(element && jsonIsObject(element)) {
        JsonObject *jsonDatasetObject = jsonAsObject(element);
        // Get space attributes
        *space = jsonObjectGetString(jsonDatasetObject,"space");
        *prime = jsonObjectGetNumber(jsonDatasetObject,"prime");
        *secnd = jsonObjectGetNumber(jsonDatasetObject,"secnd");
        // Get dsorg object
        JsonObject *dsOrg = jsonObjectGetObject(jsonDatasetObject,"dsorg");
        *organization = jsonObjectGetString(dsOrg,"organization");
        *maxRecordLen = jsonObjectGetNumber(dsOrg,"maxRecordLen");
        *totalBlockSize = jsonObjectGetNumber(dsOrg,"totalBlockSize");
        *isPDSE = jsonObjectGetBoolean(dsOrg,"isPDSE");
        // Get recfm object
        JsonObject *recfm = jsonObjectGetObject(jsonDatasetObject,"recfm");
        *recordLength = jsonObjectGetString(recfm,"recordLength");
        *isBlocked = jsonObjectGetBoolean(recfm,"isBlocked");
      }
    }
  }
  SLHFree(slh);
}

int setAttrForDSCopyAndRespondIfError(HttpResponse *response, JsonBuffer *buffer, char* datasetAttributes, bool isSourceMember) {
  char *organization = NULL;
  char *space = NULL;
  char *recordLength = NULL;
  char *dsnt = NULL;
  int maxRecordLen = 0;
  int totalBlockSize = 0;
  int prime = 0;
  int secnd = 0;
  bool isBlocked = NULL;
  bool isPDSE = NULL;
  char recFormat[3];
  int dirBlock = 0;
  int isPDS = 0;

  getDatasetAttributes(buffer, &organization, &space, &prime, &secnd, &maxRecordLen, &totalBlockSize, &recordLength, &isBlocked, &isPDSE);

  if(!strcmp(recordLength, "U")) {
    respondWithError(response, HTTP_STATUS_BAD_REQUEST,"Undefined-length dataset");
    return ERROR_UNDEFINED_LENGTH_DATASET;
  }

  if(organization == NULL) {
    respondWithError(response, HTTP_STATUS_BAD_REQUEST,"Source dataset does not exist");
    return ERROR_DATASET_NOT_EXIST;
  }

  if(!strcmp(organization, "sequential") || isSourceMember) {
    // Target is a Physical Sequential dataset
    // Pasting a PS as PS or a member as PS dataset [PS -> PS OR Member -> PS]
    organization = "PS";
    dsnt = "";
  } else {
    organization = "PO";
    dsnt = (isPDSE) ? "PDSE" : "PDS";
    // Hardcoding the directory block attribute because datasetMetadata API does not return it.
    dirBlock = 10;
    isPDS = 1;
  }

  strcpy(recFormat, recordLength);
  if(isBlocked) {
    strcat(recFormat, "B");
  }

  sprintf(datasetAttributes, "{\"ndisp\": \"CATALOG\",\"status\": \"NEW\",\"dsorg\": \"%s\",\"space\": \"%s\",\"blksz\": %d,\"lrecl\": %d,\"recfm\": \"%s\",\"close\": \"true\",\"dir\": %d,\"prime\": %d,\"secnd\": %d,\"avgr\": \"U\",\"dsnt\": \"%s\"}\0", organization, space, totalBlockSize, maxRecordLen, recFormat, dirBlock, prime, secnd, dsnt);

  return isPDS;
}

void getTargetDsnRecordInfo(char* targetDataset, char** recordFormat, int* recordLength) {
  // Buffer to save attributes for target dataset
  JsonBuffer *datasetAttrBuffer = makeJsonBuffer();
  jsonPrinter *jPrinter = makeBufferNativeJsonPrinter(CCSID_UTF_8, datasetAttrBuffer);
  jsonStart(jPrinter);

  // To get the attributes for target dataset
  DatasetMetadataQueryParms metaParams = {0};
  metaParams.flags = DSMETA_FLAGS_ADD_QUALIFIERS | DSMETA_FLAGS_DETAIL | DSMETA_FLAGS_LIST_MEMBERS;
  metaParams.types = defaultDatasetTypesAllowed;
  getDatasetMetadata(targetDataset, &metaParams, jPrinter);
  jsonEnd(jPrinter);

  int targetRecLen = 0;
  char* recFormat = NULL;

  ShortLivedHeap *slh = makeShortLivedHeap(0x10000,0x10);
  char errorBuffer[2048];
  Json *json = jsonParseUnterminatedString(slh,
                                             datasetAttrBuffer->data, datasetAttrBuffer->len,
                                             errorBuffer, sizeof(errorBuffer));

  if (json) {
    if (jsonIsObject(json)){
      JsonObject *jsonObject = jsonAsObject(json);
      //Get array of datasets
      JsonArray *datasetArray = jsonObjectGetArray(jsonObject,"datasets");
      int i = 0;
      Json *element = jsonArrayGetItem(datasetArray,i);
      if(element && jsonIsObject(element)) {
        JsonObject *jsonDatasetObject = jsonAsObject(element);
        // Get dsorg object
        JsonObject *dsOrg = jsonObjectGetObject(jsonDatasetObject,"dsorg");
        *recordLength = jsonObjectGetNumber(dsOrg,"maxRecordLen");
        // Get recfm object
        JsonObject *recfm = jsonObjectGetObject(jsonDatasetObject,"recfm");
        *recordFormat = jsonObjectGetString(recfm,"recordLength");
      }
    }
  }
  safeFree((char*)datasetAttrBuffer, datasetAttrBuffer->size);
  SLHFree(slh);
}

int streamDatasetForCopyAndRespond(HttpResponse *response, char *sourceDataset, int sourceRecordLen, char *targetDataset, bool isTargetMember, char* msgBuffer, char* eTag) {

  FILE *inDataset = fopen(sourceDataset,"rb, type=record");

  char responseMessage[100];
  int responseCode = 0;
  int rc = 0;

  if (inDataset == NULL) {
    rc = deleteDatasetOrMember(response, targetDataset, responseMessage, &responseCode);
    respondWithError(response,HTTP_STATUS_NOT_FOUND,"Source dataset could not be opened or does not exist");
    return ERROR_OPENING_DATASET;
  }

  FILE *outDataset = fopen(targetDataset, "wb, recfm=*, type=record");

  if (outDataset == NULL) {
    rc = deleteDatasetOrMember(response, targetDataset, responseMessage, &responseCode);
    respondWithError(response,HTTP_STATUS_NOT_FOUND,"Target dataset could not be opened or does not exist");
    fclose(inDataset);
    return ERROR_OPENING_DATASET;
  }

  ICSFDigest digest;
  char hash[32];

  int rcEtag = icsfDigestInit(&digest, ICSF_DIGEST_SHA1);
  if (rcEtag) { //if etag generation has an error, just don't send it.
    zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_WARNING,  "ICSF error for SHA etag init for write, %d\n",rcEtag);
  }

  int targetRecordLen = 0;
  char* recFormat = NULL;

  getTargetDsnRecordInfo(targetDataset, &recFormat, &targetRecordLen);

  if(isTargetMember) {
    if(targetRecordLen < sourceRecordLen) {
      fclose(inDataset);
      fclose(outDataset);
      respondWithError(response, HTTP_STATUS_INTERNAL_SERVER_ERROR, "Cannot copy dataset. Record length for target dataset is shorter than the source");
      rc = deleteDatasetOrMember(response, targetDataset, responseMessage, &responseCode);
      return ERROR_COPYING_DATASET;
    }
  }

  // int bufferSize = sourceRecordLen+1;
  int bufferSize = targetRecordLen+1;
  char buffer[bufferSize];
  int bytesRead = 0;
  int bytesWritten = 0;
  int recordsWritten = 0;

  while (!feof(inDataset)){
    bytesRead = fread(buffer,1,sourceRecordLen,inDataset);

    if (bytesRead > 0 && !ferror(inDataset)) {
      // Right-pad the record with spaces if necessary
      if ((bytesRead < targetRecordLen) && !strcmp(recFormat, "F")) {
        memset(buffer + bytesRead, 0x40, targetRecordLen - bytesRead);
        bytesRead = targetRecordLen; // Update the number of bytes read
      }
      bytesWritten = fwrite(buffer,1,bytesRead,outDataset);

      if ((bytesWritten < 0 && ferror(outDataset)) || ((bytesWritten != bytesRead) && strcmp(recFormat, "V"))){
        zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG, "Copy Failed. Error writing to the dataset, rc=%d\n", bytesWritten);
        fclose(inDataset);
        fclose(outDataset);
        respondWithError(response,HTTP_STATUS_INTERNAL_SERVER_ERROR,"Copy Failed. Error writing to dataset");
        rc = deleteDatasetOrMember(response, targetDataset, responseMessage, &responseCode);
        return ERROR_COPYING_DATASET;
      } else if (!rcEtag) {
        rcEtag = icsfDigestUpdate(&digest, buffer, bytesWritten);
      }
      recordsWritten++;
    } else if (ferror(inDataset)) {
      fclose(inDataset);
      fclose(outDataset);
      respondWithError(response,HTTP_STATUS_INTERNAL_SERVER_ERROR,"Copy Failed. Error writing to the dataset");
      rc = deleteDatasetOrMember(response, targetDataset, responseMessage, &responseCode);
      zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_DEBUG,  "Error reading DSN=%s, rc=%d\n", sourceDataset, bytesRead);
      return ERROR_COPYING_DATASET;
    }
  }
  if (!rcEtag) { rcEtag = icsfDigestFinish(&digest, hash); }
  if (rcEtag) {
    zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_WARNING,  "ICSF error for SHA etag, %d\n",rcEtag);
  }

  sprintf(msgBuffer, "Pasted dataset %s with %d records", targetDataset, recordsWritten);

  if (!rcEtag) {
    // Convert hash text to hex.
    int eTagLength = digest.hashLength*2;
    memset(eTag, '\0', eTagLength);
    int len = digest.hashLength;
    simpleHexPrint(eTag, hash, digest.hashLength);
  }

  fclose(inDataset);
  fclose(outDataset);

  return 0;
}

int readWriteToDatasetAndRespond(HttpResponse *response, char* sourceDataset, char* targetDataset, bool isTargetMember, char* msgBuffer, char* etag) {
  DatasetName dsn;
  DatasetMemberName memberName;
  extractDatasetAndMemberName(sourceDataset, &dsn, &memberName);

  DynallocDatasetName daDsn;
  DynallocMemberName daMember;
  memcpy(daDsn.name, dsn.value, sizeof(daDsn.name));
  memcpy(daMember.name, memberName.value, sizeof(daMember.name));
  DynallocDDName daDDname = {.name = "????????"};

  int daRC = RC_DYNALLOC_OK, daSysRC = 0, daSysRSN = 0;
  daRC = dynallocAllocDataset(
      &daDsn,
      IS_DAMEMBER_EMPTY(daMember) ? NULL : &daMember,
      &daDDname,
      DYNALLOC_DISP_SHR,
      DYNALLOC_ALLOC_FLAG_NO_CONVERSION | DYNALLOC_ALLOC_FLAG_NO_MOUNT,
      &daSysRC, &daSysRSN
  );

  char responseMessage[100];
  int responseCode = 0;
  int rc = 0;

  if (daRC != RC_DYNALLOC_OK) {
    zowelog(NULL, LOG_COMP_DATASERVICE, ZOWE_LOG_DEBUG,
      	    "error: ds alloc dsn=\'%44.44s\', member=\'%8.8s\', dd=\'%8.8s\',"
            " rc=%d sysRC=%d, sysRSN=0x%08X (read)\n",
            daDsn.name, daMember.name, daDDname.name, daRC, daSysRC, daSysRSN);

    rc = deleteDatasetOrMember(response, targetDataset, responseMessage, &responseCode);

    char responseMessage[100];
    int responseCode = 0;

    getDYNALLOCErrorCodeAndMsg(daRC, daSysRC, daSysRSN,
                             &daDsn, &daMember, "r", responseMessage, &responseCode);
    respondWithMessage(response, responseCode, responseMessage);

    return ERROR_ALLOCATING_DATASET;
  }
  zowelog(NULL, LOG_COMP_DATASERVICE, ZOWE_LOG_DEBUG,
          "debug: reading dsn=\'%44.44s\', member=\'%8.8s\', dd=\'%8.8s\'\n",
          daDsn.name, daMember.name, daDDname.name);

  DDName ddName;
  memcpy(&ddName.value, &daDDname.name, sizeof(ddName.value));

  char ddPath[16];
  snprintf(ddPath, sizeof(ddPath), "DD:%8.8s", ddName.value);

  int lrecl = getLreclOrRespondError(response, &dsn, ddPath);
  if (!lrecl) {
    daRC = dynallocUnallocDatasetByDDName(&daDDname, DYNALLOC_UNALLOC_FLAG_NONE,
                                        &daSysRC, &daSysRSN);
    if (daRC != RC_DYNALLOC_OK) {
      zowelog(NULL, LOG_COMP_DATASERVICE, ZOWE_LOG_DEBUG,
            "error: ds unalloc dsn=\'%44.44s\', member=\'%8.8s\', dd=\'%8.8s\',"
            " rc=%d sysRC=%d, sysRSN=0x%08X (read)\n",
            daDsn.name, daMember.name, daDDname.name, daRC, daSysRC, daSysRSN, "read");
    }

    rc = deleteDatasetOrMember(response, targetDataset, responseMessage, &responseCode);

    return ERROR_COPYING_DATASET;
  }

  rc = streamDatasetForCopyAndRespond(response, ddPath, lrecl, targetDataset, isTargetMember, msgBuffer, etag);
  daRC = dynallocUnallocDatasetByDDName(&daDDname, DYNALLOC_UNALLOC_FLAG_NONE,
                                        &daSysRC, &daSysRSN);
  if (daRC != RC_DYNALLOC_OK) {
    zowelog(NULL, LOG_COMP_DATASERVICE, ZOWE_LOG_DEBUG,
            "error: ds unalloc dsn=\'%44.44s\', member=\'%8.8s\', dd=\'%8.8s\',"
            " rc=%d sysRC=%d, sysRSN=0x%08X (read)\n",
            daDsn.name, daMember.name, daDDname.name, daRC, daSysRC, daSysRSN, "read");
  }
  return rc;
}

int checkIfDatasetExistsAndRespond(HttpResponse* response, char* dataset, bool isMember) {

  if(isMember) {
    FILE* memberExists = fopen(dataset,"r");
    if(memberExists) {
      if (fclose(memberExists) != 0) {
        zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_WARNING, "ERROR CLOSING FILE");
        respondWithJsonError(response, "Could not close dataset", 500, "Internal Server Error");
        return ERROR_CLOSING_DATASET;
      }
      else {
        // respondWithJsonError(response, "Member already exists", 400, "Bad Request");
        // return ERROR_MEMBER_ALREADY_EXISTS;
        return 1;
      }
    }
    return 0;
  }

  int datasetCount = 0;

  // Buffer to save attributes for target dataset
  JsonBuffer *datasetAttrBuffer = makeJsonBuffer();
  jsonPrinter *jPrinter = makeBufferNativeJsonPrinter(CCSID_UTF_8, datasetAttrBuffer);
  jsonStart(jPrinter);

  // To get the attributes for target dataset
  DatasetMetadataQueryParms metaParams = {0};
  metaParams.flags = DSMETA_FLAGS_ADD_QUALIFIERS;
  metaParams.types = defaultDatasetTypesAllowed;
  getDatasetMetadata(dataset, &metaParams, jPrinter);
  jsonEnd(jPrinter);

  ShortLivedHeap *slh = makeShortLivedHeap(0x10000,0x10);
  char errorBuffer[2048];
  Json *json = jsonParseUnterminatedString(slh,
                                             datasetAttrBuffer->data, datasetAttrBuffer->len,
                                             errorBuffer, sizeof(errorBuffer));

  if (json) {
    if (jsonIsObject(json)){
      JsonObject *jsonObject = jsonAsObject(json);
      //Get array of datasets
      JsonArray *datasetArray = jsonObjectGetArray(jsonObject,"datasets");
      datasetCount = jsonArrayGetCount(datasetArray);
    }
  }

  safeFree((char*)datasetAttrBuffer, datasetAttrBuffer->size);
  SLHFree(slh);

  if(datasetCount > 0) {
    // respondWithJsonError(response, "Target dataset already exists", 400, "Bad Request");
    // return ERROR_DATASET_ALREADY_EXIST;
    return 1;
  }
  return 0;
}

void pasteAsDatasetMember(HttpResponse *response, char* sourceDataset, char* targetDataset) {
  bool isTargetMember = true;

  int reasonCode = 0;
  int rc = createDataset(response, targetDataset, NULL, 0, &reasonCode);
  if(rc != 0) {
    return;
  }

  char msgBuffer[128];
  char etag[128];

  rc = readWriteToDatasetAndRespond(response, sourceDataset, targetDataset, isTargetMember, msgBuffer, etag);
  if(rc >= 0) {
    jsonPrinter *p = respondWithJsonPrinter(response);
    setResponseStatus(response, 201, "Successfully Copied Dataset");
    setDefaultJSONRESTHeaders(response);
    writeHeader(response);
    jsonStart(p);

    jsonAddString(p, "msg", msgBuffer);
    jsonAddString(p, "etag", etag);

    jsonEnd(p);
    finishResponse(response);
  }
  return;
}

void pastePDSDirectory(HttpResponse *response, JsonBuffer *buffer, char* sourceDataset, char* targetDataset) {
  ShortLivedHeap *slh = makeShortLivedHeap(0x10000,0x10);
  char errorBuffer[2048];
  char newMemberName[44];
  char sourceMemberName[44];
  Json *json = jsonParseUnterminatedString(slh,
                                             buffer->data, buffer->len,
                                             errorBuffer, sizeof(errorBuffer));
  // Format for target and source dataset is : //'DATASETNAME'.
  // To remove the preceding //'
  char* tarDataset = targetDataset+3;
  size_t targetLen = strlen(tarDataset);

  char* srcDataset = sourceDataset+3;
  size_t sourceLen = strlen(srcDataset);

  // To remove the last '
  char updatedTargetDataset[targetLen];
  strncpy(updatedTargetDataset, tarDataset, targetLen - 1);
  updatedTargetDataset[targetLen - 1] = '\0';

  char updatedSourceDataset[sourceLen];
  strncpy(updatedSourceDataset, srcDataset, sourceLen - 1);
  updatedSourceDataset[sourceLen - 1] = '\0';

  if (json) {
    if (jsonIsObject(json)){
      JsonObject *jsonObject = jsonAsObject(json);
      // Get dataset array
      JsonArray *datasetArray = jsonObjectGetArray(jsonObject,"datasets");
      int i = 0;
      Json *element = jsonArrayGetItem(datasetArray,i);
      if(element && jsonIsObject(element)) {
        JsonObject *jsonDatasetObject = jsonAsObject(element);
        // Get members array
        JsonArray *membersArray = jsonObjectGetArray(jsonDatasetObject,"members");
        int memCount = jsonArrayGetCount(membersArray);
        for(int j=0; j<memCount; j++) {
          Json *memberObject = jsonArrayGetItem(membersArray,j);
          if(memberObject && jsonIsObject(memberObject)) {
            JsonObject *jsonMemberObject = jsonAsObject(memberObject);
            char* memName = jsonObjectGetString(jsonMemberObject,"name");
            // memset(newMemberName, '\0', sizeof(newMemberName));
            sprintf(newMemberName, "//'%s(%s)'", updatedTargetDataset, memName);
            sprintf(sourceMemberName, "//'%s(%s)'", updatedSourceDataset, memName);

            int reasonCode = 0;
            int rc = createDataset(response, newMemberName, NULL, 0, &reasonCode);
            if(rc != 0) {
              SLHFree(slh);
              return;
            }

            char msgBuffer[128];
            char etag[128];

            rc = readWriteToDatasetAndRespond(response, sourceMemberName, newMemberName, false, msgBuffer, etag);
            if(rc < 0) {
              SLHFree(slh);
              return;
            }
          }
        }
        jsonPrinter *p = respondWithJsonPrinter(response);
        setResponseStatus(response, 201, "Successfully Copied Dataset");
        setDefaultJSONRESTHeaders(response);
        writeHeader(response);
        jsonStart(p);

        char msg[128];
        sprintf(msg, "Pasted dataset %s", targetDataset);
        jsonAddString(p, "msg", msg);

        jsonEnd(p);
        finishResponse(response);
      }
    }
  }
  SLHFree(slh);
}

void copyDatasetAndRespond(HttpResponse *response, char* sourceDataset, char* targetDataset) {
  #ifdef __ZOWE_OS_ZOS
  HttpRequest *request = response->request;

  if (sourceDataset == NULL || strlen(sourceDataset) < 1){
    respondWithError(response,HTTP_STATUS_BAD_REQUEST,"No source dataset name given");
    return;
  }
  if (targetDataset == NULL || strlen(targetDataset) < 1){
    respondWithError(response,HTTP_STATUS_BAD_REQUEST,"No target dataset name given");
    return;
  }

  if(!isDatasetPathValid(sourceDataset)){
    respondWithError(response,HTTP_STATUS_BAD_REQUEST,"Invalid dataset path");
    return;
  }

  if(!isDatasetPathValid(targetDataset)){
    respondWithError(response,HTTP_STATUS_BAD_REQUEST,"Invalid dataset path");
    return;
  }

  /* From here on, we know we have a valid data path */
  DatasetName sourceDsnName;
  DatasetMemberName sourceMemName;
  extractDatasetAndMemberName(sourceDataset, &sourceDsnName, &sourceMemName);

  char CSIType = getCSIType(sourceDataset);
  if (isVsam(CSIType)) {
    respondWithError(response, HTTP_STATUS_BAD_REQUEST,"Copy not supported for VSAM DATASET");
    return;
  }

  // Checking if source dataset is a member
  DynallocDatasetName daSourceDsnName;
  DynallocMemberName daSourceMemName;
  memcpy(daSourceDsnName.name, sourceDsnName.value, sizeof(daSourceDsnName.name));
  memcpy(daSourceMemName.name, sourceMemName.value, sizeof(daSourceMemName.name));

  bool isSourceMemberEmpty = IS_DAMEMBER_EMPTY(daSourceMemName);

  int srcDsnExists = checkIfDatasetExistsAndRespond(response, sourceDataset, !isSourceMemberEmpty);
  if(srcDsnExists < 0 ) {
    return;
  } else if(srcDsnExists == 0) {
    respondWithJsonError(response, "Source dataset does not exist", 400, "Bad Request");
    return;
  }

  DatasetName targetDsnName;
  DatasetMemberName targetMemName;
  extractDatasetAndMemberName(targetDataset, &targetDsnName, &targetMemName);

 // Checking if target dataset is a member
  DynallocDatasetName daTargetDsnName;
  DynallocMemberName daTargetMemName;
  memcpy(daTargetDsnName.name, targetDsnName.value, sizeof(daTargetDsnName.name));
  memcpy(daTargetMemName.name, targetMemName.value, sizeof(daTargetMemName.name));

  bool isTargetMemberEmpty = IS_DAMEMBER_EMPTY(daTargetMemName);

  int tarDsnExists = checkIfDatasetExistsAndRespond(response, targetDataset, !isTargetMemberEmpty);
  if(tarDsnExists < 0 ) {
    return;
  } else if(tarDsnExists == 1) {
    respondWithJsonError(response, "Target dataset already exists", 400, "Bad Request");
    return;
  }

  bool isTargetMember = false;

  // Pasting as PS dataset [PS -> PS]
  // Buffer to save attributes for source dataset
  JsonBuffer *datasetAttrBuffer = makeJsonBuffer();
  jsonPrinter *jPrinter = makeBufferNativeJsonPrinter(CCSID_UTF_8, datasetAttrBuffer);
  jsonStart(jPrinter);

  // To get the attributes for source dataset
  DatasetMetadataQueryParms metaParams = {0};
  metaParams.flags = DSMETA_FLAGS_ADD_QUALIFIERS | DSMETA_FLAGS_DETAIL | DSMETA_FLAGS_LIST_MEMBERS;
  metaParams.types = defaultDatasetTypesAllowed;
  getDatasetMetadata(sourceDataset, &metaParams, jPrinter);
  jsonEnd(jPrinter);

  // To set attributes for target dataset
  char datasetAttributes[300];
  int isPDS = setAttrForDSCopyAndRespondIfError(response, datasetAttrBuffer, datasetAttributes, !isSourceMemberEmpty);

  if(isPDS < 0) {
    return;
  }

  // Pasting as a dataset member [PS -> Member OR Member -> Member]
  if(!isTargetMemberEmpty && (!isPDS || !isSourceMemberEmpty)){
    int targetDsnExists = checkIfDatasetExistsAndRespond(response, targetDataset, false);
    if(targetDsnExists < 0) {
      safeFree((char*)datasetAttrBuffer, datasetAttrBuffer->size);
      return;
    } else if(targetDsnExists == 0) {
      respondWithJsonError(response, "Cannot paste member. Target dataset does not exist.", 400, "Bad Request");
      safeFree((char*)datasetAttrBuffer, datasetAttrBuffer->size);
      return;
    } else if(targetDsnExists == 1) {
      safeFree((char*)datasetAttrBuffer, datasetAttrBuffer->size);
      return pasteAsDatasetMember(response, sourceDataset, targetDataset);
    }
  }

  int reasonCode = 0;
  int rc = createDataset(response, targetDataset, datasetAttributes, strlen(datasetAttributes), &reasonCode);

  if(rc != 0) {
    safeFree((char*)datasetAttrBuffer, datasetAttrBuffer->size);
    return;
  }

  if(isPDS == 1) {
    // Paste the entire PDS(E) directory
    if(isTargetMemberEmpty) {
      pastePDSDirectory(response, datasetAttrBuffer, sourceDataset, targetDataset);
      safeFree((char*)datasetAttrBuffer, datasetAttrBuffer->size);
      return;
    } else {
      respondWithError(response, HTTP_STATUS_BAD_REQUEST, "Invalid Target. Cannot paste PDS(E) as a member");
      safeFree((char*)datasetAttrBuffer, datasetAttrBuffer->size);
      return;
    }
  }

  safeFree((char*)datasetAttrBuffer, datasetAttrBuffer->size);

  char msgBuffer[128];
  char etag[128];

  rc = readWriteToDatasetAndRespond(response, sourceDataset, targetDataset, isTargetMember, msgBuffer, etag);

  if(rc >= 0) {
    jsonPrinter *p = respondWithJsonPrinter(response);
    setResponseStatus(response, 201, "Successfully Copied Dataset");
    setDefaultJSONRESTHeaders(response);
    writeHeader(response);
    jsonStart(p);

    jsonAddString(p, "msg", msgBuffer);
    jsonAddString(p, "etag", etag);

    jsonEnd(p);
    finishResponse(response);
  }

  #endif /* __ZOWE_OS_ZOS */
}

static int dsnLen(const char *dsnOrMember) {
  int len = 0;
  while (dsnOrMember[len] != ' ') len++;
  return len;
}

static int dsnEndsWith(const char *dsn, const char *suffix, int suffixLen) {
  int len = dsnLen(dsn);
  int chk = len - suffixLen;
  if (chk < 0 || (len - chk) < 3) {
    return 0;
  }
  return memcmp(dsn + chk, suffix, suffixLen) ? 0 : 1;
}

static int dsnCat(char *dsn, const char *suffix, int suffixLen) {
  int len = dsnLen(dsn);
  if (len + suffixLen > DSN_MAX_LENGTH) {
    return 1;
  }
  memcpy(dsn + len, suffix, suffixLen);
  return 0;
}

static void getDatasetMetadata(const char* datasetPath, const DatasetMetadataQueryParms *queryParams, jsonPrinter *jPrinter) {
#ifdef __ZOWE_OS_ZOS
  DatasetName dsnName;
  DatasetMemberName memName;
  extractDatasetAndMemberName(datasetPath, &dsnName, &memName);

  int datasetTypeCount = (queryParams->types == NULL) ? 3 : strlen(queryParams->types);
  int includeUnprintable = (queryParams->flags & DSMETA_FLAGS_UNPRINTABLE) ? TRUE : FALSE;

  if(queryParams->flags & DSMETA_FLAGS_ADD_QUALIFIERS) {
    #define DSN_QUALIFIER ".**"
    #define DSN_QUALIFIER_LEN (sizeof(DSN_QUALIFIER) - 1)
    if (!dsnEndsWith(dsnName.value, DSN_QUALIFIER, DSN_QUALIFIER_LEN)) {
        dsnCat(dsnName.value, DSN_QUALIFIER, DSN_QUALIFIER_LEN);
    }
  }

  int fieldCount = defaultCSIFieldCount;
  char **csiFields = defaultCSIFields;
  char dsnNameNullTerm[45] = {0};
  memcpy(dsnNameNullTerm, dsnName.value, sizeof(dsnName.value));
  nullTerminate(dsnNameNullTerm, sizeof(dsnNameNullTerm) - 1);
  csi_parmblock * __ptr32 returnParms = (csi_parmblock* __ptr32)safeMalloc31(sizeof(csi_parmblock),"CSI ParmBlock");
  EntryDataSet *entrySet = returnEntries(dsnNameNullTerm, queryParams->types, datasetTypeCount, queryParams->workAreaSize, csiFields, fieldCount, queryParams->resumeName, queryParams->resumeCatalogName, returnParms);
  char *resumeName = returnParms->resume_name;
  char *catalogName = returnParms->catalog_name;
  int isResume = (returnParms->is_resume == 'Y');

  char volser[7];
  memset(volser,0,7);

  {
    jsonAddInt(jPrinter,"hasMore",isResume);
    if (isResume) {
      jsonAddUnterminatedString(jPrinter,"resumeName",resumeName,44);
      jsonAddUnterminatedString(jPrinter,"resumeCatalogName",catalogName,44);
    }
    jsonStartArray(jPrinter,"datasets");
    for (int i = 0; i < entrySet->length; i++){
      EntryData *entry = entrySet->entries[i];

      if (entry) {
        int fieldDataLength = entry->data.fieldInfoHeader.totalLength;
        int entrySize = sizeof(EntryData)+fieldDataLength-4; /* -4 for the fact that the length is 4 from end of EntryData */
        int isMigrated = FALSE;
        jsonStartObject(jPrinter, NULL);
        char *datasetName = entry->name;
        jsonAddUnterminatedString(jPrinter, "name", datasetName, sizeof(entry->name));
        jsonAddUnterminatedString(jPrinter, "csiEntryType", &entry->type, 1);
        int volserLength = 0;
        memset(volser, 0, sizeof(volser));
        char type = entry->type;
        if (type == 'A' || type == 'B' || type == 'D' || type == 'H'){
          char *fieldData = (char*)entry+sizeof(EntryData);
          unsigned short *fieldLengthArray = ((unsigned short *)((char*)entry+sizeof(EntryData)));
          char *fieldValueStart = (char*)entry+sizeof(EntryData)+fieldCount*sizeof(short);
          for (int j=0; j<fieldCount; j++){
            if (!strcmp(csiFields[j],"VOLSER  ") && fieldLengthArray[j]){
              volserLength = 6; /* may contain spaces */
              memcpy(volser,fieldValueStart,volserLength);
              jsonAddString(jPrinter,"volser",volser);
              if (!strcmp(volser,"MIGRAT") || !strcmp(volser,"ARCIVE")){
                isMigrated = TRUE;
              }
              break;
            }
            fieldValueStart += fieldLengthArray[j];
          }
        }

        int notMigratedOrWantMigrate = !isMigrated || (queryParams->flags & DSMETA_FLAGS_MIGRATE);

        if ((queryParams->flags & DSMETA_FLAGS_DETAIL) && notMigratedOrWantMigrate){
          addDetailedDatasetMetadata(datasetName, sizeof(entry->name), volser, volserLength, jPrinter);
        }
        
        if (((queryParams->flags & DSMETA_FLAGS_LIST_MEMBERS) || (memName.value[0] != ' ')) && notMigratedOrWantMigrate) {
          addMemberedDatasetMetadata(datasetName, sizeof(entry->name),
                                     volser, volserLength,
                                     memName.value, dsnLen(memName.value),
                                     jPrinter, includeUnprintable);
        }

        jsonEndObject(jPrinter);
      }
    }
    jsonEndArray(jPrinter);
  }
  freeEntryDataSet(entrySet);
  safeFree31((char*)returnParms,sizeof(csi_parmblock));

#else
  (void)datasetPath;
  (void)queryParams;
  (void)jPrinter;
#endif /* __ZOWE_OS_ZOS */
}

void respondWithDatasetMetadata(HttpResponse *response) {
#ifdef __ZOWE_OS_ZOS
  HttpRequest *request = response->request;
  char *datasetOrMember = stringListPrint(request->parsedFile, 2, 2, "?", 0); /*get search term*/

  if (datasetOrMember == NULL || strlen(datasetOrMember) < 1){
    respondWithError(response,HTTP_STATUS_BAD_REQUEST,"No dataset name given");
    return;
  }

  char *username = response->request->username;
  char *percentDecoded = cleanURLParamValue(response->slh, datasetOrMember);
  char *absDsPathTemp = stringConcatenate(response->slh, "//'", percentDecoded);
  char *absDsPath = stringConcatenate(response->slh, absDsPathTemp, "'");

  if(!isDatasetPathValid(absDsPath)){
    respondWithError(response,HTTP_STATUS_BAD_REQUEST,"Invalid dataset path");
    return;
  }

  /* From here on, we know we have a valid data path */

  DatasetMetadataQueryParms metaParams = {0};

  HttpRequestParam *addQualifiersParam = getCheckedParam(request,"addQualifiers");
  if (addQualifiersParam && !strcmp(addQualifiersParam->stringValue, "true")) {
    metaParams.flags |= DSMETA_FLAGS_ADD_QUALIFIERS;
  }

  HttpRequestParam *detailParam = getCheckedParam(request,"detail");
  if (detailParam && !strcmp(detailParam->stringValue, "true")) {
    metaParams.flags |= DSMETA_FLAGS_DETAIL;
  }

  HttpRequestParam *typesParam = getCheckedParam(request,"types");
  metaParams.types = (typesParam ? typesParam->stringValue : defaultDatasetTypesAllowed);

  HttpRequestParam *listMembersParam = getCheckedParam(request,"listMembers");
  if (listMembersParam && !strcmp(listMembersParam->stringValue, "true")) {
    metaParams.flags |= DSMETA_FLAGS_LIST_MEMBERS;
  }

  HttpRequestParam *workAreaSizeParam = getCheckedParam(request,"workAreaSize");
  metaParams.workAreaSize = (workAreaSizeParam ? workAreaSizeParam->intValue : 0);

  HttpRequestParam *migratedParam = getCheckedParam(request,"includeMigrated");
  if (migratedParam && !strcmp(migratedParam->stringValue, "true")) {
    metaParams.flags |= DSMETA_FLAGS_MIGRATE;
  }

  HttpRequestParam *unprintableParam = getCheckedParam(request,"includeUnprintable");
  if (unprintableParam && !strcmp(unprintableParam->stringValue, "true")) {
    metaParams.flags |= DSMETA_FLAGS_UNPRINTABLE;
  }

  HttpRequestParam *resumeNameParam = getCheckedParam(request,"resumeName");
  char *resumeNameArg = (resumeNameParam ? resumeNameParam->stringValue : NULL);

  HttpRequestParam *resumeCatalogNameParam = getCheckedParam(request,"resumeCatalogName");
  char *resumeCatalogNameArg = (resumeCatalogNameParam ? resumeCatalogNameParam->stringValue : NULL);

  if (!resumeNameArg && !resumeCatalogNameArg) {
  } else if (resumeNameArg && !resumeCatalogNameArg) {
    respondWithError(response, HTTP_STATUS_BAD_REQUEST,"Missing resume catalog name");
    return;
  } else if (!resumeNameArg && resumeCatalogNameArg) {
    respondWithError(response, HTTP_STATUS_BAD_REQUEST,"Missing resume dataset name");
    return;
  } else if (strlen(resumeCatalogNameArg) > 44) {
    respondWithError(response, HTTP_STATUS_BAD_REQUEST,"Malformed resume catalog name");
    return;
  } else if (strlen(resumeNameArg) > 44) {
    respondWithError(response, HTTP_STATUS_BAD_REQUEST,"Malformed resume dataset name");
    return;
  } else {
    metaParams.resumeName = resumeNameArg;
    metaParams.resumeCatalogName = resumeCatalogNameArg;
  }

  jsonPrinter *jPrinter = respondWithJsonPrinter(response);
  setResponseStatus(response, 200, "OK");
  setDefaultJSONRESTHeaders(response);
  writeHeader(response);

  jsonStart(jPrinter);
  jsonAddString(jPrinter,"_objectType","com.rs.mvd.base.dataset.metadata");
  jsonAddString(jPrinter,"_metadataVersion","1.1");

  getDatasetMetadata(absDsPath, &metaParams, jPrinter);

  jsonEnd(jPrinter);
  finishResponse(response);

#endif /* __ZOWE_OS_ZOS */
}

#define HLQ_FIRST_CHAR_COUNT 29
static const char hlqFirstChar[HLQ_FIRST_CHAR_COUNT] = {'A','B','C','D','E','F','G','H','I','J','K','L','M','N','O','P','Q','R','S','T','U','V','W','X','Y','Z','$','@','#'};

#ifdef __ZOWE_OS_ZOS
/*
  The HLQ cache is shared by every request to /datasetMetadata/hlq, and each request runs in its own subtask.
  A snapshot is never modified once it is published. Each request holds a reference to the snapshot it is
  reading, so a refresh can replace the cached one without freeing what another request is still using.
  The lock is only held to move pointers and reference counts, never across a CSI query or while writing a response.
 */

static void freeHLQSnapshot(HLQCacheSnapshot *snapshot) {
  EntryDataSet *hlqSet = snapshot->hlqSet;
  if (hlqSet != NULL) {
    if (hlqSet->entries != NULL) {
      for (int i = 0; i < hlqSet->length; i++){
        EntryData *entry = hlqSet->entries[i];
        if (entry) {
          int fieldDataLength = entry->data.fieldInfoHeader.totalLength;
          int entrySize = sizeof(EntryData)+fieldDataLength-4; /* -4 for the fact that the length is 4 from end of EntryData */
          safeFree((char*)entry,entrySize);
        }
      }
      safeFree((char*)hlqSet->entries,sizeof(EntryData*)*(hlqSet->length));
    }
    safeFree((char*)hlqSet,sizeof(EntryDataSet));
  }
  if (snapshot->parmblocks != NULL) {
    /* there is one parmblock per HLQ first character, not one per entry */
    for (int i = 0; i < HLQ_FIRST_CHAR_COUNT; i++){
      if (snapshot->parmblocks[i] != NULL) {
        safeFree31((char*)snapshot->parmblocks[i],sizeof(csi_parmblock));
      }
    }
    safeFree31((char*)snapshot->parmblocks,HLQ_FIRST_CHAR_COUNT*sizeof(csi_parmblock* __ptr32));
  }
  safeFree((char*)snapshot,sizeof(HLQCacheSnapshot));
}

static void releaseHLQSnapshot(MetadataQueryCache *metadataQueryCache, HLQCacheSnapshot *snapshot) {
  pthread_mutex_lock(&metadataQueryCache->lock);
  int remainingReferences = --snapshot->refCount;
  pthread_mutex_unlock(&metadataQueryCache->lock);
  if (remainingReferences == 0) {
    freeHLQSnapshot(snapshot);
  }
}

/* Returns the cached snapshot with a reference for the caller to release, or NULL if nothing is cached */
static HLQCacheSnapshot *acquireCachedHLQSnapshot(MetadataQueryCache *metadataQueryCache) {
  pthread_mutex_lock(&metadataQueryCache->lock);
  HLQCacheSnapshot *snapshot = metadataQueryCache->snapshot;
  if (snapshot != NULL) {
    snapshot->refCount++;
  }
  pthread_mutex_unlock(&metadataQueryCache->lock);
  return snapshot;
}

/* Makes the snapshot the cached one in place of any previous snapshot. The caller keeps its own reference. */
static void publishHLQSnapshot(MetadataQueryCache *metadataQueryCache, HLQCacheSnapshot *snapshot) {
  pthread_mutex_lock(&metadataQueryCache->lock);
  HLQCacheSnapshot *previousSnapshot = metadataQueryCache->snapshot;
  snapshot->refCount++; /* the reference held by the cache */
  metadataQueryCache->snapshot = snapshot;
  pthread_mutex_unlock(&metadataQueryCache->lock);
  if (previousSnapshot != NULL) {
    releaseHLQSnapshot(metadataQueryCache, previousSnapshot);
  }
}

/* Returns a snapshot that is not yet cached, with a reference for the caller to release */
static HLQCacheSnapshot *queryHLQSnapshot(char *typesArg, int datasetTypeCount, int workAreaSizeArg,
                                          char **csiFields, int fieldCount) {
  HLQCacheSnapshot *snapshot = (HLQCacheSnapshot*)safeMalloc(sizeof(HLQCacheSnapshot),"HLQ Cache Snapshot");
  snapshot->parmblocks = (csi_parmblock* __ptr32 * __ptr32)safeMalloc31(HLQ_FIRST_CHAR_COUNT*sizeof(csi_parmblock* __ptr32),"CSI Parm Results");
  snapshot->hlqSet = getHLQs(typesArg, datasetTypeCount, workAreaSizeArg, csiFields, fieldCount, snapshot->parmblocks);
  snapshot->refCount = 1;
  return snapshot;
}
#endif /* __ZOWE_OS_ZOS */

void respondWithHLQNames(HttpResponse *response, MetadataQueryCache *metadataQueryCache) {
#ifdef __ZOWE_OS_ZOS
  HttpRequest *request = response->request;
  setResponseStatus(response, 200, "OK");
  setDefaultJSONRESTHeaders(response);
  jsonPrinter *jPrinter = respondWithJsonPrinter(response);
  writeHeader(response);
  EntryDataSet *hlqSet;
  csi_parmblock * __ptr32 * __ptr32 returnParmsArray;
  char **csiFields = defaultCSIFields;
  int fieldCount = defaultCSIFieldCount;

  HttpRequestParam *cacheParam = getCheckedParam(request,"updateCache");
  char *cacheArg = (cacheParam ? cacheParam->stringValue : NULL);

  int updateCache = (cacheArg != NULL && !strcmp(cacheArg,"true"));

  HLQCacheSnapshot *snapshot = (updateCache ? NULL : acquireCachedHLQSnapshot(metadataQueryCache));
  if (snapshot == NULL){
    HttpRequestParam *typesParam = getCheckedParam(request,"types");
    char *typesArg = (typesParam ? typesParam->stringValue : defaultDatasetTypesAllowed);
    int datasetTypeCount = (typesArg == NULL) ? 3 : strlen(typesArg);

    HttpRequestParam *workAreaSizeParam = getCheckedParam(request,"workAreaSize");
    int workAreaSizeArg = (workAreaSizeParam ? workAreaSizeParam->intValue : 0);

    snapshot = queryHLQSnapshot(typesArg, datasetTypeCount, workAreaSizeArg, csiFields, fieldCount);
    publishHLQSnapshot(metadataQueryCache, snapshot);
  }
  hlqSet = snapshot->hlqSet;
  returnParmsArray = snapshot->parmblocks;
  jsonStart(jPrinter);
  {
    char letterOrSymbol[2];
    letterOrSymbol[1] = '\0';
    jsonStartArray(jPrinter,"csiResults");
    for (int i = 0; i < HLQ_FIRST_CHAR_COUNT; i++){
      strncpy(letterOrSymbol,hlqFirstChar+i,1);
      jsonStartObject(jPrinter,NULL);
      jsonAddString(jPrinter, "name", letterOrSymbol);
      csi_parmblock *returnParms = returnParmsArray[i];
      int isResume = (returnParms->is_resume == 'Y');
      jsonAddInt(jPrinter,"hasMore",isResume);
      if (isResume){
        jsonAddUnterminatedString(jPrinter,"resumeName",returnParms->resume_name,sizeof(returnParms->resume_name));
        jsonAddUnterminatedString(jPrinter,"resumeCatalogName",returnParms->catalog_name,sizeof(returnParms->catalog_name));
      }
      jsonEndObject(jPrinter);
    }
    jsonEndArray(jPrinter);

    jsonStartArray(jPrinter,"datasets");
    fflush(stdout);
    for (int i = 0; i < hlqSet->length;i++){
      EntryData *entry = hlqSet->entries[i];
      if (entry) {
        int fieldDataLength = entry->data.fieldInfoHeader.totalLength;
        int entrySize = sizeof(EntryData)+fieldDataLength-4; /* -4 for the fact that the length is 4 from end of EntryData */
        if (isBlanks(entry->name, 0, sizeof(entry->name))){
          continue;
        }
        jsonStartObject(jPrinter, NULL);
        jsonAddUnterminatedString(jPrinter, "name", entry->name, sizeof(entry->name));
        jsonAddUnterminatedString(jPrinter, "type", &entry->type, 1);
        char type = entry->type;
        if (type == 'A' || type == 'B' || type == 'D' || type == 'H'){
          int fieldDataLength = entry->data.fieldInfoHeader.totalLength;
          char *fieldData = (char*)entry+sizeof(EntryData);
          unsigned short *fieldLengthArray = ((unsigned short *)((char*)entry+sizeof(EntryData)));
          char *fieldValueStart = (char*)entry+sizeof(EntryData)+fieldCount*sizeof(short);
          for (int j=0; j<fieldCount; j++){
            if (!strcmp(csiFields[j],"VOLSER  ") && fieldLengthArray[j]){
              jsonAddUnterminatedString(jPrinter,"VOLSER",fieldValueStart,fieldLengthArray[j]);
              break;
            }
            fieldValueStart += fieldLengthArray[j];
          }
        }

        jsonEndObject(jPrinter);
      }
    }
    jsonEndArray(jPrinter);
  }
  jsonEnd(jPrinter);
  releaseHLQSnapshot(metadataQueryCache, snapshot);
  finishResponse(response);     
#endif /* __ZOWE_OS_ZOS */
}

/* Returns a quantity of tracks or cylinders for dynalloc in case the user asked for bytes */
/* Yes, these are approximations but if people really want exact numbers they should use cyl & trk */
static int getDSSizeValueFromType(int quantity, char *spaceType) {
  if (!strcmp(spaceType, "CYL")) {
    return quantity;
  } else if (!strcmp(spaceType, "TRK")) {
    return quantity;
  } else if (!strcmp(spaceType, "BYTE")) {
    return quantity / bytesPerTrack;
  } else if (!strcmp(spaceType, "KB")) {
    return (quantity*1024) / bytesPerTrack;
  } else if (!strcmp(spaceType, "MB")) {
    return (quantity*1048576) / bytesPerCylinder;
  }
  return quantity;
}

static int setDatasetAttributesForCreation(JsonObject *object, int *configsCount, TextUnit **inputTextUnit) {
  JsonProperty *currentProp = jsonObjectGetFirstProperty(object);
  Json *value = NULL;
  int parmDefn = DALDSORG_NULL;
  int type = TEXT_UNIT_NULL;
  int rc = 0;

  parmDefn = DISP_NEW; //ONLY one for create
  rc = setTextUnit(TEXT_UNIT_CHAR, 0, NULL, parmDefn, DALSTATS, configsCount, inputTextUnit);


  // most parameters below explained here https://www.ibm.com/docs/en/zos/2.1.0?topic=dfsms-zos-using-data-sets
  // or here https://www.ibm.com/docs/en/zos/2.1.0?topic=function-non-jcl-dynamic-allocation-functions
  // or here https://www.ibm.com/docs/en/zos/2.1.0?topic=function-dsname-allocation-text-units
  
  while(currentProp != NULL){
    value = jsonPropertyGetValue(currentProp);
    char *propString = jsonPropertyGetKey(currentProp);

    if(propString != NULL){
      errno = 0;
      if (!strcmp(propString, "dsorg")) {
        char *valueString = jsonAsString(value);
        if (valueString != NULL) {
          parmDefn = (!strcmp(valueString, "PS")) ? DALDSORG_PS : DALDSORG_PO;
          rc = setTextUnit(TEXT_UNIT_INT16, 0, NULL, parmDefn, DALDSORG, configsCount, inputTextUnit);
        }
      } else if(!strcmp(propString, "blksz")) {
        // https://www.ibm.com/docs/en/zos/2.1.0?topic=statement-blksize-parameter
        int64_t valueInt = jsonAsInt64(value);
        if(valueInt != 0){
          if (valueInt <= 0x7FF8 && valueInt >= 0) { //<-- If DASD, if tape, it can be 80000000
            type = TEXT_UNIT_INT16;
          } else if (valueInt <= 0x80000000){
            type = TEXT_UNIT_LONGINT;
          }
          if(type != TEXT_UNIT_NULL) {
            rc = setTextUnit(type, 0, NULL, valueInt, DALBLKSZ, configsCount, inputTextUnit);
          }
        }
      } else if(!strcmp(propString, "lrecl")) {
        int valueInt = jsonAsNumber(value);
        if (valueInt == 0x8000 || (valueInt <= 0x7FF8 && valueInt >= 0)) {
          rc = setTextUnit(TEXT_UNIT_INT16, 0, NULL, valueInt, DALLRECL, configsCount, inputTextUnit);
        }
      } else if(!strcmp(propString, "volser")) {
        char *valueString = jsonAsString(value);
        if (valueString != NULL) {
          int valueStrLen = strlen(valueString);
          if (valueStrLen <= VOLSER_SIZE){
            rc = setTextUnit(TEXT_UNIT_STRING, VOLSER_SIZE, &(valueString)[0], 0, DALVLSER, configsCount, inputTextUnit);
          }
        }
      } else if(!strcmp(propString, "recfm")) {
        char *valueString = jsonAsString(value);
        if (valueString != NULL) {
          int valueStrLen = strlen(valueString);
          int setRECFM = 0;
          if (indexOf(valueString, valueStrLen, 'A', 0) != -1){
            setRECFM = setRECFM | DALRECFM_A;
          }
          if (indexOf(valueString, valueStrLen, 'B', 0) != -1){
            setRECFM = setRECFM | DALRECFM_B;
          }
          if (indexOf(valueString, valueStrLen, 'V', 0) != -1){
            setRECFM = setRECFM | DALRECFM_V;
          }
          if (indexOf(valueString, valueStrLen, 'F', 0) != -1){
            setRECFM = setRECFM | DALRECFM_F;
          }
          if (indexOf(valueString, valueStrLen, 'U', 0) != -1){
            setRECFM = setRECFM | DALRECFM_U;
          }
          rc = setTextUnit(TEXT_UNIT_CHAR, 0, NULL, setRECFM, DALRECFM, configsCount, inputTextUnit);
        }
      } else if(!strcmp(propString, "blkln")
                && !jsonObjectHasKey(object, "space")) { //mutually exclusive with daltrk, dalcyl
        // https://www.ibm.com/docs/en/zos/2.1.0?topic=units-block-length-specification-key-0009
        int valueInt = jsonAsNumber(value);
        if (valueInt <= 0xFFFF && valueInt >= 0){
          rc = setTextUnit(TEXT_UNIT_INT24, 0, NULL, valueInt, DALBLKLN, configsCount, inputTextUnit);
        }
        if (jsonObjectHasKey(object, "prime")) { //in tracks for blkln
          int primeSize = jsonObjectGetNumber(object, "prime");
          if (primeSize <= 0xFFFFFF && primeSize >= 0) {
            rc = setTextUnit(TEXT_UNIT_INT24, 0, NULL, primeSize, DALPRIME, configsCount, inputTextUnit);
          }
        }
        if (jsonObjectHasKey(object, "secnd")) { //in tracks for blkln
          int secondarySize = jsonObjectGetNumber(object, "secnd");
          if (secondarySize <= 0xFFFFFF && secondarySize >= 0) {
            rc = setTextUnit(TEXT_UNIT_INT24, 0, NULL, secondarySize, DALSECND, configsCount, inputTextUnit);
          }
        }
      } else if (!strcmp(propString, "ndisp")) {
        char *valueString = jsonAsString(value);
        if (valueString != NULL) {
          if (!strcmp(valueString, "KEEP")){
            parmDefn = DISP_KEEP;
          } else {
            parmDefn = DISP_CATLG;
          }
          rc = setTextUnit(TEXT_UNIT_CHAR, 0, NULL, parmDefn, DALNDISP, configsCount, inputTextUnit);
        }
      } else if(!strcmp(propString, "strcls")) {
        char *valueString = jsonAsString(value);
        if (valueString != NULL) {
          int valueStrLen = strlen(valueString);
          if (valueStrLen <= CLASS_WRITER_SIZE){
            rc = setTextUnit(TEXT_UNIT_STRING, CLASS_WRITER_SIZE, &(valueString)[0], 0, DALSTCL, configsCount, inputTextUnit);
          }
        }
      } else if(!strcmp(propString, "mngcls")) {
        char *valueString = jsonAsString(value);
        if (valueString != NULL) {
          int valueStrLen = strlen(valueString);
          if (valueStrLen <= CLASS_WRITER_SIZE){
            rc = setTextUnit(TEXT_UNIT_STRING, CLASS_WRITER_SIZE, &(valueString)[0], 0, DALMGCL, configsCount, inputTextUnit);
          }
        }
      } else if(!strcmp(propString, "datacls")) {
        char *valueString = jsonAsString(value);
        if (valueString != NULL) {
          int valueStrLen = strlen(valueString);
          if (valueStrLen <= CLASS_WRITER_SIZE){
            rc = setTextUnit(TEXT_UNIT_STRING, CLASS_WRITER_SIZE, &(valueString)[0], 0, DALDACL, configsCount, inputTextUnit);
          }
        }
      } else if(!strcmp(propString, "space")) {
        char *spaceType = jsonAsString(value);
        if (spaceType != NULL) {
          if (!strcmp(spaceType, "CYL")) {
            parmDefn = DALCYL;
          } else if (!strcmp(spaceType, "TRK")) {
            // https://www.ibm.com/docs/en/zos/2.1.0?topic=units-track-space-type-trk-specification-key-0007
            parmDefn = DALTRK;
          } else if (!strcmp(spaceType, "BYTE")) {
            parmDefn = DALTRK;
          } else if (!strcmp(spaceType, "KB")) {
            parmDefn = DALTRK;
          } else if (!strcmp(spaceType, "MB")) {
            parmDefn = DALCYL;
          }
          if(parmDefn != DALDSORG_NULL) {
            rc = setTextUnit(TEXT_UNIT_BOOLEAN, 0, NULL, 0, parmDefn, configsCount, inputTextUnit);
          }
          if (jsonObjectHasKey(object, "prime")) { //in tracks for blkln
            int primeSize = jsonObjectGetNumber(object, "prime");
            if (primeSize <= 0xFFFFFF && primeSize >= 0) {
              rc = setTextUnit(TEXT_UNIT_INT24, 0, NULL, getDSSizeValueFromType(primeSize, spaceType), DALPRIME, configsCount, inputTextUnit);
            }
          }
          if (jsonObjectHasKey(object, "secnd")) { //in tracks for blkln
            int secondarySize = jsonObjectGetNumber(object, "secnd");
            if (secondarySize <= 0xFFFFFF && secondarySize >= 0) {
              rc = setTextUnit(TEXT_UNIT_INT24, 0, NULL, getDSSizeValueFromType(secondarySize, spaceType), DALSECND, configsCount, inputTextUnit);
            }
          }
        }
      } else if(!strcmp(propString, "dir")) {
        int valueInt = jsonAsNumber(value);
        if (valueInt <= 0xFFFFFF && valueInt >= 0) {
          rc = setTextUnit(TEXT_UNIT_INT24, 0, NULL, valueInt, DALDIR, configsCount, inputTextUnit);
        }
      } else if(!strcmp(propString, "avgr")) {
        // https://www.ibm.com/docs/en/zos/2.1.0?topic=statement-avgrec-parameter
        char *valueString = jsonAsString(value);
        if (valueString != NULL) {
          if (!strcmp(valueString, "M")) {
            parmDefn = DALDSORG_MREC;
          } else if (!strcmp(valueString, "K")) {
            parmDefn = DALDSORG_KREC;
          } else if (!strcmp(valueString, "U")) {
            parmDefn = DALDSORG_UREC;
          }
          if(parmDefn != DALDSORG_NULL) {
            rc = setTextUnit(TEXT_UNIT_CHAR, 0, NULL, parmDefn, DALAVGR, configsCount, inputTextUnit);
          }
        }
      } else if(!strcmp(propString, "dsnt")) {
        // https://www.ibm.com/docs/en/zos/2.3.0?topic=jcl-allocating-system-managed-data-sets
        char *valueString = jsonAsString(value);
        if (valueString != NULL) {
          if (!strcmp(valueString, "PDSE")) {
            parmDefn = DALDSORG_PDSE;
          } else if (!strcmp(valueString, "PDS")) {
            parmDefn = DALDSORG_PDS;
          } else if (!strcmp(valueString, "HFS")) {
            parmDefn = DALDSORG_HFS;
          } else if (!strcmp(valueString, "EXTREQ")) {
            parmDefn = DALDSORG_EXTREQ;
          } else if (!strcmp(valueString, "EXTPREF")) {
            parmDefn = DALDSORG_EXTPREF;
          } else if (!strcmp(valueString, "BASIC")) {
            parmDefn = DALDSORG_BASIC;
          } else if (!strcmp(valueString, "LARGE")) {
            parmDefn = DALDSORG_LARGE;
          }
          if(parmDefn != DALDSORG_NULL) {
            rc = setTextUnit(TEXT_UNIT_CHAR, 0, NULL, parmDefn, DALDSNT, configsCount, inputTextUnit);
          }
        }
      }
      
    }
    if(rc == -1) {
      break;
    }
    currentProp = jsonObjectGetNextProperty(currentProp);
    parmDefn = DALDSORG_NULL;
    type = TEXT_UNIT_NULL;
  }
  return rc;
}

static int getDSCB(const DatasetName* datasetName, char* dscb, int bufferSize){
  if (bufferSize < INDEXED_DSCB){
    zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_WARNING, 
            "DSCB of size %d is too small, must be at least %d", bufferSize, INDEXED_DSCB);
    return 1;
  }
  Volser volser = {0};

  int volserSuccess = getVolserForDataset(datasetName, &volser);
  if(!volserSuccess){
    int rc = obtainDSCB1(datasetName->value, sizeof(datasetName->value),
                           volser.value, sizeof(volser.value),
                           dscb);
    if (rc == 0){
      if (DSCB_TRACE){
        zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_WARNING, "DSCB for %.*s found\n", sizeof(&datasetName->value), datasetName->value);
        dumpbuffer(dscb,INDEXED_DSCB);
      }
    }
    return 0;
  }
  else {
    return 1;
  }
}

int createDatasetMember(HttpResponse* response, DatasetName* datasetName, char* absolutePath) {
  char dscb[INDEXED_DSCB] = {0};
  int bufferSize = sizeof(dscb);
  if (getDSCB(datasetName, dscb, bufferSize) != 0) {
    respondWithJsonError(response, "Error decoding dataset", 400, "Bad Request");
    return ERROR_DECODING_DATASET;
  }
  else {
    if (!isPartionedDataset(dscb)) {
      respondWithJsonError(response, "Dataset must be PDS/E", 400, "Bad Request");
      return ERROR_INCORRECT_DATASET_TYPE;
    }
    else {
      char *overwriteParam = getQueryParam(response->request,"overwrite");
      int overwrite = (overwriteParam != NULL && !strcmp(overwriteParam, "true")) ? TRUE : FALSE;
      FILE* memberExists = fopen(absolutePath,"r");
      if (memberExists && overwrite != TRUE) {
        if (fclose(memberExists) != 0) {
            zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_WARNING, "ERROR CLOSING FILE");
            respondWithJsonError(response, "Could not close dataset", 500, "Internal Server Error");
            return ERROR_CLOSING_DATASET;
        }
        else {
          respondWithJsonError(response, "Member already exists and overwrite not specified", 400, "Bad Request");
          return ERROR_MEMBER_ALREADY_EXISTS;
        }
      }
      else { 
        if (memberExists) {
          if (fclose(memberExists) != 0) {
            zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_WARNING, "ERROR CLOSING FILE");
            respondWithJsonError(response, "Could not close dataset", 500, "Internal Server Error");
            return ERROR_CLOSING_DATASET;
          }
        }
        FILE* newMember = fopen(absolutePath, "w");
        if (!newMember){
          respondWithJsonError(response, "Bad dataset name", 400, "Bad Request");
          return ERROR_BAD_DATASET_NAME;
        }
        if (fclose(newMember) == 0){
          return 0;
        }
        else {
          zowelog(NULL, LOG_COMP_RESTDATASET, ZOWE_LOG_WARNING, "ERROR CLOSING FILE");
          respondWithJsonError(response, "Could not close dataset", 500, "Internal Server Error");
          return ERROR_CLOSING_DATASET;
        }
      }
    }
  }
  return 0;
}

int createDataset(HttpResponse* response, char* absolutePath, char* datasetAttributes, int translationLength, int* reasonCode) {
  #ifdef __ZOWE_OS_ZOS
  DatasetName datasetName;
  DatasetMemberName memberName;
  extractDatasetAndMemberName(absolutePath, &datasetName, &memberName);

  DynallocDatasetName daDatasetName;
  DynallocMemberName daMemberName;
  memcpy(daDatasetName.name, datasetName.value, sizeof(daDatasetName.name));
  memcpy(daMemberName.name, memberName.value, sizeof(daMemberName.name));

  DynallocDDName daDDName = {.name = "????????"};

  int daRC = RC_DYNALLOC_OK, daSysReturnCode = 0, daSysReasonCode = 0;

  bool isMemberEmpty = IS_DAMEMBER_EMPTY(daMemberName);

  if(!isMemberEmpty){
    return createDatasetMember(response, &datasetName, absolutePath);
  }

  int configsCount = 0;
  char ddNameBuffer[DD_NAME_LEN+1] = "MVD00000";
  TextUnit *inputTextUnit[TOTAL_TEXT_UNITS] = {NULL};

  ShortLivedHeap *slh = makeShortLivedHeap(0x10000,0x10);
  char errorBuffer[2048];
  Json *json = jsonParseUnterminatedString(slh,
                                             datasetAttributes, translationLength,
                                             errorBuffer, sizeof(errorBuffer));

  int returnCode = 0;
  if (json) {
    if (jsonIsObject(json)){
      JsonObject * jsonObject = jsonAsObject(json);
      returnCode = setTextUnit(TEXT_UNIT_STRING, DATASET_NAME_LEN, &datasetName.value[0], 0, DALDSNAM, &configsCount, inputTextUnit);
      if(returnCode == 0) {
        returnCode = setTextUnit(TEXT_UNIT_STRING, DD_NAME_LEN, ddNameBuffer, 0, DALDDNAM, &configsCount, inputTextUnit);
      }
      if(returnCode == 0) {
        returnCode = setDatasetAttributesForCreation(jsonObject, &configsCount, inputTextUnit);
      }
    }
  } else {
    respondWithError(response, HTTP_STATUS_BAD_REQUEST, "Invalid JSON request body");
    SLHFree(slh);
    return ERROR_INVALID_JSON_BODY;
  }

  if (returnCode == 0) {
    returnCode = dynallocNewDataset(inputTextUnit, configsCount, reasonCode);
    int ddNumber = 1;
    while (*reasonCode==0x4100000 && ddNumber < 100000) {
      sprintf(ddNameBuffer, "MVD%05d", ddNumber);
      int ddconfig = 1;
      setTextUnit(TEXT_UNIT_STRING, DD_NAME_LEN, ddNameBuffer, 0, DALDDNAM, &ddconfig, inputTextUnit);
      returnCode = dynallocNewDataset(inputTextUnit, configsCount, reasonCode);
      ddNumber++;
    }
  }

  if (returnCode) {
    zowelog(NULL, LOG_COMP_DATASERVICE, ZOWE_LOG_WARNING,
            "error: ds alloc dsn=\'%44.44s\' dd=\'%8.8s\', sysRC=%d, sysRSN=0x%08X\n",
            daDatasetName.name, ddNameBuffer, returnCode, *reasonCode);
    respondWithError(response, HTTP_STATUS_INTERNAL_SERVER_ERROR, "Unable to allocate a DD for ACB");
    SLHFree(slh);
    return ERROR_ALLOCATING_DATASET;
  }

  memcpy(daDDName.name, ddNameBuffer, DD_NAME_LEN);
  daRC = dynallocUnallocDatasetByDDName(&daDDName, DYNALLOC_UNALLOC_FLAG_NONE, &returnCode, reasonCode);
  if (daRC != RC_DYNALLOC_OK) {
    zowelog(NULL, LOG_COMP_DATASERVICE, ZOWE_LOG_WARNING,
            "error: ds unalloc dsn=\'%44.44s\' dd=\'%8.8s\', rc=%d sysRC=%d, sysRSN=0x%08X\n",
            daDatasetName.name, daDDName.name, daRC, returnCode, *reasonCode);
    respondWithError(response, HTTP_STATUS_INTERNAL_SERVER_ERROR, "Unable to deallocate DDNAME");
    SLHFree(slh);
    return ERROR_DEALLOCATING_DATASET;
  }
  SLHFree(slh);
  return 0;
  #endif
}

void createDatasetAndRespond(HttpResponse* response, char* absolutePath, int jsonMode) {
  #ifdef __ZOWE_OS_ZOS
  HttpRequest *request = response->request;

  if (!isDatasetPathValid(absolutePath)) {
    respondWithError(response, HTTP_STATUS_BAD_REQUEST, "Invalid dataset name");
    return;
  }

  if (jsonMode != TRUE) { /*TODO add support for updating files with raw bytes instead of JSON*/
    respondWithError(response, HTTP_STATUS_BAD_REQUEST,"Cannot update file without JSON formatted record request");
    return;
  }

  char *contentBody = request->contentBody;
  int bodyLength = strlen(contentBody);

  char *convertedBody = safeMalloc(bodyLength*4,"writeDatasetConvert");
  int conversionBufferLength = bodyLength*4;
  int translationLength;
  int outCCSID = NATIVE_CODEPAGE;
  int reasonCode;

  int returnCode = convertCharset(contentBody,
                              bodyLength,
                              CCSID_UTF_8,
                              CHARSET_OUTPUT_USE_BUFFER,
                              &convertedBody,
                              conversionBufferLength,
                              outCCSID,
                              NULL,
                              &translationLength,
                              &reasonCode);

  if (returnCode == 0) {
    returnCode = createDataset(response, absolutePath, convertedBody, translationLength, &reasonCode);
  }

  if(returnCode == 0) {
    response200WithMessage(response, "Successfully created dataset");
  }

  safeFree(convertedBody,conversionBufferLength);
  #endif
}

#endif /* not METTLE - the whole module */


/*
  This program and the accompanying materials are
  made available under the terms of the Eclipse Public License v2.0 which accompanies
  this distribution, and is available at https://www.eclipse.org/legal/epl-v20.html
  
  SPDX-License-Identifier: EPL-2.0
  
  Copyright Contributors to the Zowe Project.
*/

