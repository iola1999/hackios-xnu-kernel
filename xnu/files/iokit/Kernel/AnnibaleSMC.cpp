/* A minimal "AppleSMC" service for a platform with no System Management Controller.
 *
 * iOS daemons take the AppleSMC service for granted: batteryintelligenced reads its
 * key table through the user client and crashes building a dictionary when the
 * lookup misses (IOServiceGetMatchingService(IOServiceMatching("AppleSMC")) returns
 * 0, its smcKeys property stays nil, and @{@"smcData": nil} is an
 * NSInvalidArgumentException -- 37 useraborts in one boot of
 * kernel-12377-say16-ubo15). IOServiceMatching is a class match, so the service
 * class below is named AppleSMC. Its user client presents an empty but valid key
 * table: '#KEY' reports 0 keys, kSMCGetKeyFromIndex returns kSMCKeyIndexRangeError
 * (0xB8) so libSMC's SMCGetKeyFromIndex returns -4 and terminates key enumeration
 * (needed by PowerlogLiteOperators in PerfPowerServices), and every other key query
 * returns kSMCKeyNotFound (0x84).
 *
 * SMCParamStruct (0xA8 bytes, verified against 23G90 /usr/lib/libSMC.dylib):
 *   0x00: uint32_t key (four-char code, e.g. '#KEY' = 0x234B4559)
 *   0x1C: uint32_t keyInfo.dataSize
 *   0x20: uint32_t keyInfo.dataType (e.g. 'ui32' = 0x75693332)
 *   0x24: uint8_t  keyInfo.dataAttributes
 *   0x28: uint8_t  result (0x00 ok, 0x84 kSMCKeyNotFound, 0xB8 kSMCKeyIndexRangeError)
 *   0x2A: uint8_t  data8 (5 = kSMCReadKey, 8 = kSMCGetKeyFromIndex, 9 = kSMCGetKeyInfo)
 *   0x30: uint8_t  bytes[120]
 * Method selectors follow AppleSMCFamily's user client: 0 open, 1 close, 2 struct call.
 */

#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/OSByteOrder.h>

#define ANN_SMC_STRUCT_SIZE     0xA8
#define ANN_SMC_KEY_OFF         0x00
#define ANN_SMC_DATASIZE_OFF    0x1C
#define ANN_SMC_DATATYPE_OFF    0x20
#define ANN_SMC_DATAATTR_OFF    0x24
#define ANN_SMC_STATUS_OFF      0x28
#define ANN_SMC_CMD_OFF         0x2A
#define ANN_SMC_BYTES_OFF       0x30

#define ANN_SMC_CMD_READ_KEY    5
#define ANN_SMC_CMD_KEY_INDEX   8
#define ANN_SMC_CMD_KEY_INFO    9

#define ANN_SMC_OK              0x00
#define ANN_SMC_KEY_NOTFOUND    0x84
#define ANN_SMC_INDEX_RANGE_ERR 0xB8

#define ANN_SMC_KEY_COUNT       0x234B4559u /* '#KEY' */
#define ANN_SMC_TYPE_UI32       0x75693332u /* 'ui32' */
#define ANN_SMC_ATTR_READ       0x80

class AppleSMCUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(AppleSMCUserClient);
public:
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleSMCUserClient, IOUserClient);

IOReturn
AppleSMCUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	(void)dispatch; (void)target; (void)reference;
	switch (selector) {
	case 0: /* kSMCUserClientOpen */
	case 1: /* kSMCUserClientClose */
		return kIOReturnSuccess;
	case 2: { /* kSMCHandleYPCEvent: the 0xA8-byte SMCParamStruct call */
		if (args->structureInput == NULL || args->structureOutput == NULL ||
		    args->structureInputSize != ANN_SMC_STRUCT_SIZE ||
		    args->structureOutputSize < ANN_SMC_STRUCT_SIZE) {
			return kIOReturnBadArgument;
		}
		const uint8_t * in = (const uint8_t *)args->structureInput;
		uint8_t * out = (uint8_t *)args->structureOutput;
		uint32_t key = 0;
		memcpy(&key, in + ANN_SMC_KEY_OFF, sizeof(key));
		uint8_t cmd = in[ANN_SMC_CMD_OFF];

		memcpy(out, in, ANN_SMC_STRUCT_SIZE);
		if (cmd == ANN_SMC_CMD_KEY_INDEX) {
			out[ANN_SMC_STATUS_OFF] = ANN_SMC_INDEX_RANGE_ERR;
		} else if (key == ANN_SMC_KEY_COUNT && cmd == ANN_SMC_CMD_KEY_INFO) {
			uint32_t sz = 4;
			uint32_t ty = ANN_SMC_TYPE_UI32;
			memcpy(out + ANN_SMC_DATASIZE_OFF, &sz, sizeof(sz));
			memcpy(out + ANN_SMC_DATATYPE_OFF, &ty, sizeof(ty));
			out[ANN_SMC_DATAATTR_OFF] = ANN_SMC_ATTR_READ;
			out[ANN_SMC_STATUS_OFF] = ANN_SMC_OK;
		} else if (key == ANN_SMC_KEY_COUNT && cmd == ANN_SMC_CMD_READ_KEY) {
			memset(out + ANN_SMC_BYTES_OFF, 0, 4);
			out[ANN_SMC_STATUS_OFF] = ANN_SMC_OK;
		} else {
			out[ANN_SMC_STATUS_OFF] = ANN_SMC_KEY_NOTFOUND;
		}
		args->structureOutputSize = ANN_SMC_STRUCT_SIZE;
		return kIOReturnSuccess;
	}
	default:
		return kIOReturnUnsupported;
	}
}

class AppleSMC : public IOService
{
	OSDeclareDefaultStructors(AppleSMC);
public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleSMC, IOService);

bool
AppleSMC::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	if (!setProperty(kIOUserClientClassKey, "AppleSMCUserClient")) {
		return false;
	}
	setName("AppleSMC");
	registerService(kIOServiceSynchronous);
	return true;
}

extern "C" bool AnnibaleSMCStart(void);

bool
AnnibaleSMCStart(void)
{
	IOPlatformExpert * provider = IOService::getPlatform();
	if (provider == NULL) {
		return false;
	}
	AppleSMC * smc = new AppleSMC;
	if (smc == NULL || !smc->init() || !smc->attach(provider) || !smc->start(provider)) {
		if (smc != NULL) {
			smc->release();
		}
		return false;
	}
	return true;
}
