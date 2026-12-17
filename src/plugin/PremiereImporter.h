#pragma once

#ifndef PRWIN_ENV
#define PRWIN_ENV 1
#endif

#include "PrSDKTypes.h"
#include "PrSDKStructs.h"
#include "PrSDKImport.h"
#include "PrSDKAudioSuite.h"
#include "PrSDKMALErrors.h"

extern "C" {

PREMPLUGENTRY DllExport xImportEntry(
    csSDK_int32 selector,
    imStdParms* stdParms,
    void* param1,
    void* param2);

} // extern "C"
