
// Copyright (c) 2026 KawaiiEngine (Sashimiso)
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.



#include "WebMiere.h"
#include "Demuxer.h"
#include "VideoDecoder.h"
#include "AudioDecoder.h"
#include "WebMiereLimits.h"
#include "PrSDKAppInfoSuite.h"
#include "PrSDKImporterFileManagerSuite.h"

#include <bcrypt.h>
#include <delayimp.h>
#include <atomic>
#include <string>
#include <cstring>
#include <mutex>
#include <new>
#include <memory>
#include <cstdint>
#include <limits>
#include <cwchar>
#include <cstdio>
#include <type_traits>
#include <unordered_map>


struct WebMiereHostMemoryAccount
{
	std::mutex						mutex;
	const PrSDKMemoryManagerSuite	*suite = nullptr;
	csSDK_int32						suiteVersion = 0;
	csSDK_uint32					pluginID = 0;
	std::atomic<int64_t>			currentDynamicBytes{0};
	int64_t							reportedDynamicBytes = 0;
	size_t							sequentialAudioHostBytes = 0;
	bool							legacyReserveTracked = false;
	csSDK_uint32					legacyReservePluginID = 0;
};


struct WebMiereInstanceLocks
{
	std::recursive_mutex			video;
	std::recursive_mutex			audio;
	std::recursive_mutex			sequentialAudio;
	WebMiereHostMemoryAccount		hostMemory;
};


struct WebMiereLegacyReserveEntry
{
	int64_t							totalBytes = 0;
};

static std::mutex gLegacyReserveMutex;
static std::unordered_map<csSDK_uint32, WebMiereLegacyReserveEntry> gLegacyReserveByPluginID;


namespace {
class WebMiereScopedLock
{
public:
	explicit WebMiereScopedLock(std::recursive_mutex *m) : mMutex(m) { if (mMutex) mMutex->lock(); }
	~WebMiereScopedLock() { if (mMutex) mMutex->unlock(); }
	WebMiereScopedLock(const WebMiereScopedLock&) = delete;
	WebMiereScopedLock& operator=(const WebMiereScopedLock&) = delete;
private:
	std::recursive_mutex *mMutex;
};


class WebMiereHandleLock
{
public:
	WebMiereHandleLock(imStdParms *stdParms, ImporterLocalRecH h)
		: mMem((stdParms != NULL && stdParms->piSuites != NULL) ? stdParms->piSuites->memFuncs : NULL)
		, mHandle(h)
		, mData(NULL)
		, mLocked(false)
	{
		if (mMem != NULL && mHandle != NULL)
		{
			mMem->lockHandle(reinterpret_cast<char**>(mHandle));
			mLocked = true;
			mData = *mHandle;
		}
	}

	~WebMiereHandleLock()
	{
		Unlock();
	}

	WebMiereHandleLock(const WebMiereHandleLock&) = delete;
	WebMiereHandleLock& operator=(const WebMiereHandleLock&) = delete;

	ImporterLocalRecP Get() const
	{
		return mData;
	}

	bool IsValid() const
	{
		return mLocked && mData != NULL;
	}

	void Refresh()
	{
		if (mLocked && mHandle != NULL)
		{
			mData = *mHandle;
		}
	}

	void Unlock()
	{
		if (mLocked && mMem != NULL && mHandle != NULL)
		{
			mMem->unlockHandle(reinterpret_cast<char**>(mHandle));
		}
		mLocked = false;
		mData = NULL;
	}

private:
	PlugMemoryFuncsPtr	mMem;
	ImporterLocalRecH	mHandle;
	ImporterLocalRecP	mData;
	bool				mLocked;
};
}


static std::recursive_mutex *
WebMiereVideoLock(ImporterLocalRecH h)
{
	if (h != NULL && *h != NULL && (*h)->locks != NULL)
	{
		return &reinterpret_cast<WebMiereInstanceLocks*>((*h)->locks)->video;
	}
	return NULL;
}


static std::recursive_mutex *
WebMiereVideoLock(ImporterLocalRecP p)
{
	if (p != NULL && p->locks != NULL)
	{
		return &reinterpret_cast<WebMiereInstanceLocks*>(p->locks)->video;
	}
	return NULL;
}


static std::recursive_mutex *
WebMiereAudioLock(ImporterLocalRecH h)
{
	if (h != NULL && *h != NULL && (*h)->locks != NULL)
	{
		return &reinterpret_cast<WebMiereInstanceLocks*>((*h)->locks)->audio;
	}
	return NULL;
}


static std::recursive_mutex *
WebMiereAudioLock(ImporterLocalRecP p)
{
	if (p != NULL && p->locks != NULL)
	{
		return &reinterpret_cast<WebMiereInstanceLocks*>(p->locks)->audio;
	}
	return NULL;
}


static std::recursive_mutex *
WebMiereSequentialAudioLock(ImporterLocalRecP p)
{
	return p && p->locks
		? &reinterpret_cast<WebMiereInstanceLocks*>(p->locks)->sequentialAudio : nullptr;
}


static void
WebMiereFreeLocks(ImporterLocalRecH h)
{
	if (h != NULL && *h != NULL && (*h)->locks != NULL)
	{
		delete reinterpret_cast<WebMiereInstanceLocks*>((*h)->locks);
		(*h)->locks = NULL;
	}
}


static bool
WebMiereEnsureLocks(ImporterLocalRecP p)
{
	if (p == NULL)
	{
		return false;
	}
	if (p->locks == NULL)
	{
		p->locks = new (std::nothrow) WebMiereInstanceLocks();
	}
	return p->locks != NULL;
}


static bool
WebMiereHasMemoryFuncs(imStdParms *stdParms)
{
	return stdParms != NULL &&
		   stdParms->piSuites != NULL &&
		   stdParms->piSuites->memFuncs != NULL;
}


static bool
WebMiereHasRequiredSuites(imStdParms *stdParms)
{
	return WebMiereHasMemoryFuncs(stdParms) &&
		   stdParms->piSuites->utilFuncs != NULL;
}


static bool
WebMiereSetImporterStreamFileCount(
	imStdParms		*stdParms,
	csSDK_uint32	importerID,
	csSDK_int32		streamIndex,
	csSDK_int32		fileCount)
{
	if (!WebMiereHasRequiredSuites(stdParms) || fileCount <= 0)
	{
		return true;
	}

	SPBasicSuite *basicSuite = stdParms->piSuites->utilFuncs->getSPBasicSuite();
	if (basicSuite == NULL || basicSuite->AcquireSuite == NULL || basicSuite->ReleaseSuite == NULL)
	{
		return true;
	}

	const void *fileManagerSuiteRaw = NULL;
	const SPErr acquireResult = basicSuite->AcquireSuite(
		kPrSDKImporterFileManagerSuite,
		kPrSDKImporterFileManagerSuiteVersion,
		&fileManagerSuiteRaw);
	const PrSDKImporterFileManagerSuite *fileManagerSuite =
		static_cast<const PrSDKImporterFileManagerSuite*>(fileManagerSuiteRaw);
	if (acquireResult != kSPNoError || fileManagerSuite == NULL)
	{
		if (acquireResult == kSPNoError)
		{
			basicSuite->ReleaseSuite(
				kPrSDKImporterFileManagerSuite,
				kPrSDKImporterFileManagerSuiteVersion);
		}
		// Non-Premiere MediaCore hosts (e.g. After Effects) may not expose
		// Importer File Manager Suite v4; skip the optional count notification.
		return true;
	}

	prSuiteError setResult = suiteError_NoError;
	if (fileManagerSuite->SetImporterStreamFileCount != NULL)
	{
		setResult = fileManagerSuite->SetImporterStreamFileCount(
			importerID, streamIndex, fileCount);
	}
	basicSuite->ReleaseSuite(
		kPrSDKImporterFileManagerSuite,
		kPrSDKImporterFileManagerSuiteVersion);
	return setResult == suiteError_NoError || setResult == suiteError_NotImplemented;
}


static void
WebMiereDisposePrivateDataHandle(imStdParms *stdParms, ImporterLocalRecH ldataH, void **privateData)
{
	if (privateData != NULL)
	{
		*privateData = NULL;
	}
	if (WebMiereHasMemoryFuncs(stdParms) && ldataH != NULL)
	{
		stdParms->piSuites->memFuncs->disposeHandle(reinterpret_cast<char**>(ldataH));
	}
}


static csSDK_uint32
WebMiereClampReserveBytes(int64_t bytes) noexcept
{
	if (bytes <= 0)
	{
		return 0u;
	}
	const int64_t maxU32 = static_cast<int64_t>((std::numeric_limits<csSDK_uint32>::max)());
	return (bytes > maxU32) ? (std::numeric_limits<csSDK_uint32>::max)() : static_cast<csSDK_uint32>(bytes);
}


// Thread-safe, lock-free accounting update; safe to invoke from background workers.
// Never calls into Premiere suites directly.
static void
WebMiereAdjustHostMemory(void *ctx, int64_t deltaBytes) noexcept
{
	if (ctx == nullptr || deltaBytes == 0)
	{
		return;
	}
	auto *account = static_cast<WebMiereHostMemoryAccount*>(ctx);
	account->currentDynamicBytes.fetch_add(deltaBytes, std::memory_order_acq_rel);
}


enum class WebMiereHostMemorySyncMode
{
	kSyncToCurrent = 0,
	kSettleReportedOnly = 1,
	kResetAndSettle = 2
};


// Must only be called on a Premiere host thread inside xImportEntry selectors,
// with NO video/audio/EditingCache locks held. Releases all internal locks
// before calling into PrSDKMemoryManagerSuite to prevent re-entrant deadlocks.
// Returns true if no host call was needed or the host call succeeded.
static bool
WebMiereSyncHostMemoryAccount(WebMiereHostMemoryAccount *account, WebMiereHostMemorySyncMode mode) noexcept
{
	if (account == nullptr)
	{
		return true;
	}

	const PrSDKMemoryManagerSuite *suite = nullptr;
	csSDK_int32 suiteVersion = 0;
	csSDK_uint32 pluginID = 0;
	int64_t diff = 0;
	bool useV4 = false;
	bool useLegacy = false;
	int64_t legacyTotal = 0;

	{
		std::lock_guard<std::mutex> lock(account->mutex);
		if (mode == WebMiereHostMemorySyncMode::kResetAndSettle)
		{
			account->currentDynamicBytes.store(0, std::memory_order_release);
			account->sequentialAudioHostBytes = 0;
		}

		int64_t target = (mode == WebMiereHostMemorySyncMode::kSyncToCurrent)
			? account->currentDynamicBytes.load(std::memory_order_acquire)
			: 0;
		if (target < 0)
		{
			target = 0;
		}
		if (account->suite == nullptr)
		{
			return account->reportedDynamicBytes == 0;
		}

		diff = target - account->reportedDynamicBytes;
		if (diff == 0)
		{
			return true;
		}

		suite = account->suite;
		suiteVersion = account->suiteVersion;
		pluginID = account->pluginID;

		if (suiteVersion >= kPrSDKMemoryManagerSuiteVersion4 &&
			suite->AdjustReservedMemorySize != nullptr)
		{
			useV4 = true;
			account->reportedDynamicBytes = target;
		}
		else if (suite->ReserveMemory != nullptr)
		{
			useLegacy = true;
			const csSDK_uint32 reserveId =
				account->legacyReserveTracked ? account->legacyReservePluginID : pluginID;
			pluginID = reserveId;
			account->reportedDynamicBytes = target;
			try
			{
				std::lock_guard<std::mutex> legLock(gLegacyReserveMutex);
				auto &entry = gLegacyReserveByPluginID[reserveId];
				entry.totalBytes += diff;
				if (entry.totalBytes < 0)
				{
					entry.totalBytes = 0;
				}
				legacyTotal = entry.totalBytes;
				if (entry.totalBytes == 0)
				{
					gLegacyReserveByPluginID.erase(reserveId);
				}
			}
			catch (...)
			{
				account->reportedDynamicBytes -= diff;
				return false;
			}
			account->legacyReserveTracked = (target != 0);
			account->legacyReservePluginID = (target != 0) ? reserveId : 0;
		}
		else
		{
			return account->reportedDynamicBytes == 0;
		}
	}

	if (useV4)
	{
		const prSuiteError err = suite->AdjustReservedMemorySize(
			pluginID,
			static_cast<csSDK_int64>(diff));
		if (err != suiteError_NoError)
		{
			std::lock_guard<std::mutex> lock(account->mutex);
			account->reportedDynamicBytes -= diff;
			if (account->reportedDynamicBytes < 0)
			{
				account->reportedDynamicBytes = 0;
			}
			return false;
		}
	}
	else if (useLegacy)
	{
		const prSuiteError err = suite->ReserveMemory(
			pluginID,
			WebMiereClampReserveBytes(legacyTotal));
		if (err != suiteError_NoError)
		{
			std::lock_guard<std::mutex> lock(account->mutex);
			account->reportedDynamicBytes -= diff;
			if (account->reportedDynamicBytes < 0)
			{
				account->reportedDynamicBytes = 0;
			}
			try
			{
				std::lock_guard<std::mutex> legLock(gLegacyReserveMutex);
				auto it = gLegacyReserveByPluginID.find(pluginID);
				if (it != gLegacyReserveByPluginID.end())
				{
					it->second.totalBytes -= diff;
					if (it->second.totalBytes <= 0)
					{
						gLegacyReserveByPluginID.erase(it);
					}
				}
				else if (diff < 0)
				{
					gLegacyReserveByPluginID[pluginID].totalBytes = -diff;
				}
			}
			catch (...)
			{
			}
			account->legacyReserveTracked = (account->reportedDynamicBytes != 0);
			account->legacyReservePluginID = account->legacyReserveTracked ? pluginID : 0;
			return false;
		}
		else
		{
			// Converge if another stream sharing pluginID updated concurrently while unlocked.
			for (int retry = 0; retry < 4; ++retry)
			{
				int64_t latestTotal = 0;
				{
					std::lock_guard<std::mutex> legLock(gLegacyReserveMutex);
					auto it = gLegacyReserveByPluginID.find(pluginID);
					if (it != gLegacyReserveByPluginID.end())
					{
						latestTotal = it->second.totalBytes;
					}
				}
				if (latestTotal == legacyTotal)
				{
					break;
				}
				legacyTotal = latestTotal;
				if (suite->ReserveMemory(pluginID, WebMiereClampReserveBytes(legacyTotal)) != suiteError_NoError)
				{
					break;
				}
			}
		}
	}
	return true;
}


class WebMiereHostMemorySyncGuard
{
public:
	WebMiereHostMemorySyncGuard() noexcept : mAccount(nullptr) {}
	~WebMiereHostMemorySyncGuard() noexcept
	{
		if (mAccount != nullptr)
		{
			WebMiereSyncHostMemoryAccount(mAccount, WebMiereHostMemorySyncMode::kSyncToCurrent);
		}
	}
	WebMiereHostMemorySyncGuard(const WebMiereHostMemorySyncGuard&) = delete;
	WebMiereHostMemorySyncGuard& operator=(const WebMiereHostMemorySyncGuard&) = delete;

	void Attach(ImporterLocalRecP ldata) noexcept
	{
		if (ldata != NULL && ldata->locks != NULL)
		{
			mAccount = &reinterpret_cast<WebMiereInstanceLocks*>(ldata->locks)->hostMemory;
		}
	}

private:
	WebMiereHostMemoryAccount *mAccount;
};


static HostMemoryTracker
WebMiereHostMemoryTracker(ImporterLocalRecP ldata) noexcept
{
	if (ldata == NULL || ldata->locks == NULL)
	{
		return {};
	}
	return {
		&WebMiereAdjustHostMemory,
		&reinterpret_cast<WebMiereInstanceLocks*>(ldata->locks)->hostMemory
	};
}


static void
WebMiereReleaseSequentialAudioHostMemory(ImporterLocalRecP ldata) noexcept
{
	if (ldata == NULL || ldata->locks == NULL)
	{
		return;
	}
	auto *account = &reinterpret_cast<WebMiereInstanceLocks*>(ldata->locks)->hostMemory;
	size_t bytes = 0;
	{
		std::lock_guard<std::mutex> lock(account->mutex);
		bytes = account->sequentialAudioHostBytes;
		account->sequentialAudioHostBytes = 0;
	}
	if (bytes > 0)
	{
		WebMiereAdjustHostMemory(account, -static_cast<int64_t>(bytes));
	}
}


static void
WebMiereSettleHostMemory(ImporterLocalRecP ldata) noexcept
{
	if (ldata == NULL || ldata->locks == NULL)
	{
		return;
	}
	WebMiereSyncHostMemoryAccount(
		&reinterpret_cast<WebMiereInstanceLocks*>(ldata->locks)->hostMemory,
		WebMiereHostMemorySyncMode::kResetAndSettle);
}


static void
WebMiereAcquireMemoryManagerSuite(imStdParms *stdParms, ImporterLocalRecP ldata)
{
	if (ldata == NULL || ldata->MemoryManagerSuite != NULL)
	{
		return;
	}
	if (ldata->BasicSuite == NULL && WebMiereHasRequiredSuites(stdParms))
	{
		ldata->BasicSuite = stdParms->piSuites->utilFuncs->getSPBasicSuite();
	}
	if (ldata->BasicSuite == NULL ||
		ldata->BasicSuite->AcquireSuite == NULL ||
		ldata->BasicSuite->ReleaseSuite == NULL)
	{
		return;
	}

	static const csSDK_int32 kVersions[] = {
		kPrSDKMemoryManagerSuiteVersion4,
		kPrSDKMemoryManagerSuiteVersion3,
		kPrSDKMemoryManagerSuiteVersion2,
		kPrSDKMemoryManagerSuiteVersion1
	};
	for (csSDK_int32 ver : kVersions)
	{
		const void *raw = NULL;
		if (ldata->BasicSuite->AcquireSuite(kPrSDKMemoryManagerSuite, ver, &raw) == kSPNoError)
		{
			if (raw != NULL)
			{
				ldata->MemoryManagerSuite =
					const_cast<PrSDKMemoryManagerSuite*>(static_cast<const PrSDKMemoryManagerSuite*>(raw));
				ldata->memoryManagerSuiteVersion = ver;
				return;
			}
			ldata->BasicSuite->ReleaseSuite(kPrSDKMemoryManagerSuite, ver);
		}
	}
}


static bool
WebMiereAcquireCoreSuites(imStdParms *stdParms, ImporterLocalRecP ldata)
{
	if (ldata == NULL)
	{
		return false;
	}
	if (ldata->BasicSuite == NULL && WebMiereHasRequiredSuites(stdParms))
	{
		ldata->BasicSuite = stdParms->piSuites->utilFuncs->getSPBasicSuite();
	}
	if (ldata->BasicSuite != NULL &&
		ldata->BasicSuite->AcquireSuite != NULL &&
		ldata->BasicSuite->ReleaseSuite != NULL)
	{
		auto acquireSlot = [&](const char *name, csSDK_int32 ver, auto **slot)
		{
			if (*slot != NULL)
			{
				return;
			}
			const void *raw = NULL;
			if (ldata->BasicSuite->AcquireSuite(name, ver, &raw) == kSPNoError)
			{
				if (raw != NULL)
				{
					using SuiteT = std::remove_pointer_t<std::decay_t<decltype(*slot)>>;
					*slot = const_cast<SuiteT*>(static_cast<const SuiteT*>(raw));
				}
				else
				{
					ldata->BasicSuite->ReleaseSuite(name, ver);
				}
			}
		};

		acquireSlot(kPrSDKPPixCreatorSuite, kPrSDKPPixCreatorSuiteVersion, &ldata->PPixCreatorSuite);
		acquireSlot(kPrSDKPPixSuite,        kPrSDKPPixSuiteVersion,        &ldata->PPixSuite);
		acquireSlot(kPrSDKPPix2Suite,       kPrSDKPPix2SuiteVersion,       &ldata->PPix2Suite);
		acquireSlot(kPrSDKTimeSuite,        kPrSDKTimeSuiteVersion,        &ldata->TimeSuite);
		WebMiereAcquireMemoryManagerSuite(stdParms, ldata);
	}

	return ldata->PPixCreatorSuite != NULL &&
		   ldata->PPixSuite != NULL &&
		   ldata->TimeSuite != NULL;
}


static void
WebMiereConfigureHostMemoryAccount(ImporterLocalRecP ldata, csSDK_uint32 pluginID) noexcept
{
	if (ldata == NULL || ldata->locks == NULL)
	{
		return;
	}
	auto *account = &reinterpret_cast<WebMiereInstanceLocks*>(ldata->locks)->hostMemory;
	bool needResync = false;
	{
		std::lock_guard<std::mutex> lock(account->mutex);
		const bool changingActiveId =
			(account->reportedDynamicBytes != 0) &&
			(account->pluginID != pluginID) &&
			(pluginID != 0);
		if (!changingActiveId)
		{
			account->suite = ldata->MemoryManagerSuite;
			account->suiteVersion = ldata->memoryManagerSuiteVersion;
			if (pluginID != 0 || account->pluginID == 0)
			{
				account->pluginID = pluginID;
			}
			return;
		}
		needResync = true;
	}

	if (needResync)
	{
		bool settledOldId = false;
		for (int attempt = 0; attempt < 4; ++attempt)
		{
			if (!WebMiereSyncHostMemoryAccount(account, WebMiereHostMemorySyncMode::kSettleReportedOnly))
			{
				return;
			}
			std::lock_guard<std::mutex> lock(account->mutex);
			if (account->reportedDynamicBytes == 0)
			{
				account->suite = ldata->MemoryManagerSuite;
				account->suiteVersion = ldata->memoryManagerSuiteVersion;
				account->pluginID = pluginID;
				settledOldId = true;
				break;
			}
		}
		if (settledOldId)
		{
			WebMiereSyncHostMemoryAccount(account, WebMiereHostMemorySyncMode::kSyncToCurrent);
		}
	}
}


static void
WebMiereReleaseSuites(ImporterLocalRecP ldata)
{
	if (ldata == NULL)
	{
		return;
	}
	if (ldata->locks != NULL)
	{
		WebMiereSettleHostMemory(ldata);
		auto *account = &reinterpret_cast<WebMiereInstanceLocks*>(ldata->locks)->hostMemory;
		std::lock_guard<std::mutex> lock(account->mutex);
		account->suite = nullptr;
		account->suiteVersion = 0;
	}
	if (ldata->BasicSuite == NULL)
	{
		return;
	}

	SPBasicSuite *bs = ldata->BasicSuite;
	if (ldata->MemoryManagerSuite != NULL)
	{
		bs->ReleaseSuite(kPrSDKMemoryManagerSuite, ldata->memoryManagerSuiteVersion);
		ldata->MemoryManagerSuite = NULL;
		ldata->memoryManagerSuiteVersion = 0;
	}
	if (ldata->PPixCreatorSuite != NULL)
	{
		bs->ReleaseSuite(kPrSDKPPixCreatorSuite, kPrSDKPPixCreatorSuiteVersion);
		ldata->PPixCreatorSuite = NULL;
	}
	if (ldata->PPixSuite != NULL)
	{
		bs->ReleaseSuite(kPrSDKPPixSuite, kPrSDKPPixSuiteVersion);
		ldata->PPixSuite = NULL;
	}
	if (ldata->PPix2Suite != NULL)
	{
		bs->ReleaseSuite(kPrSDKPPix2Suite, kPrSDKPPix2SuiteVersion);
		ldata->PPix2Suite = NULL;
	}
	if (ldata->TimeSuite != NULL)
	{
		bs->ReleaseSuite(kPrSDKTimeSuite, kPrSDKTimeSuiteVersion);
		ldata->TimeSuite = NULL;
	}
	ldata->BasicSuite = NULL;
}


static bool
WebMiereComputeFrameRatePrTime(PrTime ticksPerSecond, int frameRateNum, int frameRateDen, PrTime *outPrTime)
{
	if (outPrTime == NULL)
	{
		return false;
	}
	*outPrTime = 0;
	if (ticksPerSecond <= 0 || frameRateNum <= 0 || frameRateDen <= 0)
	{
		return false;
	}
	if (ticksPerSecond > (std::numeric_limits<PrTime>::max)() / static_cast<PrTime>(frameRateDen))
	{
		return false;
	}

	const PrTime ticksTimesDen = ticksPerSecond * static_cast<PrTime>(frameRateDen);
	const PrTime prTime = ticksTimesDen / static_cast<PrTime>(frameRateNum);
	if (prTime <= 0)
	{
		return false;
	}
	*outPrTime = prTime;
	return true;
}


static bool
WebMiereEnsureFrameRatePrTime(ImporterLocalRecP ldata)
{
	if (ldata == NULL ||
		ldata->TimeSuite == NULL ||
		ldata->TimeSuite->GetTicksPerSecond == NULL)
	{
		return false;
	}

	PrTime ticksPerSecond = 0;
	if (ldata->TimeSuite->GetTicksPerSecond(&ticksPerSecond) != suiteError_NoError)
	{
		return false;
	}

	PrTime frameRatePrTime = 0;
	if (!WebMiereComputeFrameRatePrTime(
			ticksPerSecond,
			ldata->frameRateScale,
			ldata->frameRateSampleSize,
			&frameRatePrTime))
	{
		return false;
	}
	ldata->frameRatePrTime = frameRatePrTime;
	return true;
}

static PrAudioSample
WebMiereSaturatingAddAudioSamples(PrAudioSample a, int64_t b)
{
	if (b <= 0)
	{
		return a;
	}
	const PrAudioSample maxValue = (std::numeric_limits<PrAudioSample>::max)();
	if (a > maxValue - static_cast<PrAudioSample>(b))
	{
		return maxValue;
	}
	return a + static_cast<PrAudioSample>(b);
}


static void
WebMiereResetFileInfoStreamFields(imFileInfoRec8 *fileInfo8)
{
	fileInfo8->hasVideo = kPrFalse;
	fileInfo8->hasAudio = kPrFalse;
	fileInfo8->streamsAsComp = kPrFalse;
	fileInfo8->streamName[0] = 0;

	fileInfo8->vidScale = 0;
	fileInfo8->vidSampleSize = 0;
	fileInfo8->vidDuration = 0;
	fileInfo8->vidDurationInFrames = 0;
	fileInfo8->vidInfo.subType = 0;
	fileInfo8->vidInfo.imageWidth = 0;
	fileInfo8->vidInfo.imageHeight = 0;
	fileInfo8->vidInfo.depth = 0;
	fileInfo8->vidInfo.fieldType = prFieldsNone;
	fileInfo8->vidInfo.alphaType = alphaNone;
	fileInfo8->vidInfo.pixelAspectNum = 0;
	fileInfo8->vidInfo.pixelAspectDen = 0;
	fileInfo8->vidInfo.supportsAsyncIO = kPrFalse;
	fileInfo8->vidInfo.supportsGetSourceVideo = kPrFalse;
	fileInfo8->vidInfo.hasPulldown = kPrFalse;

	fileInfo8->audInfo.numChannels = 0;
	fileInfo8->audInfo.sampleRate = 0.0f;
	fileInfo8->audInfo.sampleType = kPrAudioSampleType_Compressed;
	fileInfo8->audDuration = 0;
}


// imQuietFile drops the OS handle, not the two SDK audio cursors. Keep
// a snapshot in privateData to distinguish a reopen from a replacement.
static BY_HANDLE_FILE_INFORMATION
WebMiereSourceInfo(HANDLE file) noexcept
{
	BY_HANDLE_FILE_INFORMATION info{};
	if (!GetFileInformationByHandle(file, &info)) return {};
	return info;
}

static BY_HANDLE_FILE_INFORMATION
WebMiereSourceInfo(const prUTF16Char *path) noexcept
{
	HANDLE file = CreateFileW(path, FILE_READ_ATTRIBUTES,
		FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
		OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE) return {};
	const auto info = WebMiereSourceInfo(file);
	CloseHandle(file);
	return info;
}

static bool
WebMiereSameSource(const ImporterLocalRec& current, const BY_HANDLE_FILE_INFORMATION& next,
	const prUTF16Char *path) noexcept
{
	const auto& old = current.sourceFile;
	// An empty snapshot means the identity could not be obtained. Never
	// resume solely because a different file occupies the same path.
	return (next.nFileSizeHigh || next.nFileSizeLow) &&
		old.dwVolumeSerialNumber == next.dwVolumeSerialNumber &&
		old.nFileIndexHigh == next.nFileIndexHigh && old.nFileIndexLow == next.nFileIndexLow &&
		old.nFileSizeHigh == next.nFileSizeHigh && old.nFileSizeLow == next.nFileSizeLow &&
		CompareFileTime(&old.ftCreationTime, &next.ftCreationTime) == 0 &&
		CompareFileTime(&old.ftLastWriteTime, &next.ftLastWriteTime) == 0 &&
		(next.nFileIndexHigh || next.nFileIndexLow || std::wcscmp(current.filePath, path) == 0);
}

static bool
WebMiereSameAudio(const MediaProbeInfo::AudioStreamProbeInfo& a,
	const MediaProbeInfo::AudioStreamProbeInfo& b) noexcept
{
	return a.ffmpegStreamIndex == b.ffmpegStreamIndex && a.codec == b.codec &&
		a.sampleRate == b.sampleRate && a.channels == b.channels &&
		a.sourceSampleFrames == b.sourceSampleFrames && a.startTime == b.startTime &&
		a.timeBaseNum == b.timeBaseNum && a.timeBaseDen == b.timeBaseDen &&
		a.initialPaddingSamples == b.initialPaddingSamples &&
		a.aac.firstPacketPts == b.aac.firstPacketPts && a.aac.firstPts == b.aac.firstPts &&
		a.aac.length == b.aac.length;
}

static void
WebMiereReleaseAudioDecoders(ImporterLocalRecP ldata)
{
	delete ldata->audioDecoder;
	ldata->audioDecoder = nullptr;
	if (ldata->sequentialAudioDecoder)
	{
		delete ldata->sequentialAudioDecoder;
		ldata->sequentialAudioDecoder = nullptr;
		WebMiereReleaseSequentialAudioHostMemory(ldata);
	}
}

static bool
WebMiereApplyProbeStreamMapping(
	ImporterLocalRecP		ldata,
	const MediaProbeInfo	&probe,
	csSDK_int32				premiereStreamIdx,
	const prUTF16Char		*path,
	const BY_HANDLE_FILE_INFORMATION& source)
{
	const int streamCount = (probe.audioStreamCount > 0) ? probe.audioStreamCount : 1;
	if (!ldata || premiereStreamIdx < 0 || premiereStreamIdx >= streamCount)
		return false;
	const auto pathLength = wcsnlen(path, _countof(ldata->filePath));
	if (pathLength == _countof(ldata->filePath)) return false;

	// Publish path, mapping and both positions together. A metadata refresh
	// must not discard buffered PCM or rewind either independent reader.
	WebMiereScopedLock videoLock(WebMiereVideoLock(ldata));
	WebMiereScopedLock normalLock(WebMiereAudioLock(ldata));
	WebMiereScopedLock sequentialLock(WebMiereSequentialAudioLock(ldata));
	const bool sameSource = WebMiereSameSource(*ldata, source, path);
	const auto *audio = probe.audioStreamCount ? &probe.audioStreams[premiereStreamIdx] : nullptr;
	if (!sameSource || !audio || !ldata->hasAudio || ldata->premiereStreamIdx != premiereStreamIdx ||
		!WebMiereSameAudio(ldata->audio, *audio))
	{
		WebMiereReleaseAudioDecoders(ldata);
		ldata->savedAudioPosition = 0;
		ldata->savedSequentialAudioPosition = 0;
	}
	if (!sameSource)
	{
		delete ldata->decoder;
		ldata->decoder = nullptr;
		ldata->frameRatePrTime = 0;
	}
	std::wmemmove(ldata->filePath, path, pathLength + 1);
	ldata->sourceFile = source;
	ldata->premiereStreamIdx = premiereStreamIdx;
	ldata->hasVideo = (premiereStreamIdx == 0) ? kPrTrue : kPrFalse;
	ldata->hasAlpha = ldata->hasVideo && probe.hasAlpha;
	ldata->hasAudio = audio ? kPrTrue : kPrFalse;
	ldata->audio = audio ? *audio : MediaProbeInfo::AudioStreamProbeInfo{};
	ldata->width = probe.width;
	ldata->height = probe.height;
	ldata->frameRateScale = probe.frameRateNum;
	ldata->frameRateSampleSize = probe.frameRateDen;
	ldata->numFrames = static_cast<csSDK_int64>(probe.numFrames);
	return true;
}


static prMALError SDKInit(imStdParms *stdParms, imImportInfoRec *importInfo);
static prMALError SDKShutdown(imStdParms *stdParms);
static prMALError SDKGetIndFormat(imStdParms *stdParms, csSDK_size_t index, imIndFormatRec *formatRec);
static prMALError SDKGetIndPixelFormat(imStdParms *stdParms, csSDK_size_t index, imIndPixelFormatRec *pixelFormatRec);
static prMALError SDKGetInfo8(imStdParms *stdParms, imFileAccessRec8 *fileAccessInfo8, imFileInfoRec8 *fileInfo8);
static prMALError SDKOpenFile8(imStdParms *stdParms, imFileRef *fileRef, imFileOpenRec8 *fileOpenRec8);
static prMALError SDKQuietFile(imStdParms *stdParms, imFileRef *fileRef, void *privateData);
static prMALError SDKCloseFile(imStdParms *stdParms, imFileRef *fileRef, void *privateData);
static prMALError SDKPreferredFrameSize(imStdParms *stdParms, imPreferredFrameSizeRec *preferredFrameSizeRec);
static prMALError SDKGetSourceVideo(imStdParms *stdParms, imFileRef fileRef, imSourceVideoRec *sourceVideoRec);
static prMALError SDKImportAudio7(imStdParms *stdParms, imFileRef fileRef, imImportAudioRec7 *audioRec7);
static prMALError SDKResetSequentialAudio(imStdParms *stdParms, imFileRef fileRef, imImportAudioRec7 *audioRec7);
static prMALError SDKGetSequentialAudio(imStdParms *stdParms, imFileRef fileRef, imImportAudioRec7 *audioRec7);


static VideoDecoder *EnsureDecoder(ImporterLocalRecH ldataH);
static AudioDecoder *EnsureAudioDecoder(ImporterLocalRecH ldataH);
static AudioDecoder *EnsureSequentialAudioDecoder(ImporterLocalRecH ldataH);


static bool       IsValidImporterFileRef(imFileRef fileRef);
static void       ReleaseOpenResources(ImporterLocalRecP ldata, imFileRef *fileRef);
static bool       IsBgraPixelFormat(PrPixelFormat fmt);
static bool       SelectBgraFallbackFormat(const imFrameFormat *formats, csSDK_int32 numFormats,
										   bool ppixAvailable,
										   csSDK_int32 nativeWidth, csSDK_int32 nativeHeight,
										   WebMiereOutputFormat *out);
static bool       SelectOutputFormat(const imFrameFormat *formats, csSDK_int32 numFormats,
									 bool ppixAvailable, bool ppix2Available,
									 csSDK_int32 nativeWidth, csSDK_int32 nativeHeight,
									 WebMiereOutputFormat *out);
static prMALError CreateOutputPPix(ImporterLocalRecP ldata, PPixHand *outFrame,
								   const WebMiereOutputFormat &fmt,
								   char **outBuffer, csSDK_int32 *outRowBytes);
static void       DisposeOutputPPix(ImporterLocalRecP ldata, PPixHand *outFrame);
#if WEBMIERE_ENABLE_YUV420P_RETURN

static prMALError TryGetSourceVideoYUV420P(ImporterLocalRecP ldata, imSourceVideoRec *sourceVideoRec,
										   const WebMiereOutputFormat &outFmt, VideoDecoder *decoder,
										   int64_t theFrame);
#endif


static csSDK_int32
WebMiereVideoSubTypeForCodec(WebMiereCodec codec) noexcept
{
	switch (codec)
	{
		case WEBMIERE_CODEC_VP9: return WEBMIERE_VIDEO_SUBTYPE_VP9;
		case WEBMIERE_CODEC_AV1: return WEBMIERE_VIDEO_SUBTYPE_AV1;
		default:                 return imSubTypeUnknown;
	}
}


static prMALError
MapSuiteErrorToImporterError(prSuiteError err) noexcept
{
	if (err == suiteError_NoError)
	{
		return malNoError;
	}
	if (err == suiteError_OutOfMemory)
	{
		return imMemErr;
	}
	return imOtherErr;
}


static bool
IsValidImporterFileRef(imFileRef fileRef)
{
	return fileRef != NULL && fileRef != imInvalidHandleValue;
}


static void
ReleaseOpenResources(
	ImporterLocalRecP	ldata,
	imFileRef			*fileRef)
{
	if (ldata)
	{
		{
			WebMiereScopedLock lock(WebMiereVideoLock(ldata));
			if (ldata->decoder)
			{
				delete ldata->decoder;
				ldata->decoder = NULL;
			}
		}
		{
			WebMiereScopedLock lock(WebMiereAudioLock(ldata));
			WebMiereScopedLock sequentialLock(WebMiereSequentialAudioLock(ldata));
			WebMiereReleaseAudioDecoders(ldata);
		}
	}

	if (fileRef && IsValidImporterFileRef(*fileRef))
	{
		if (ldata && ldata->fileRef == *fileRef)
		{
			ldata->fileRef = imInvalidHandleValue;
		}
		CloseHandle(*fileRef);
		*fileRef = imInvalidHandleValue;
	}

	if (ldata && IsValidImporterFileRef(ldata->fileRef))
	{
		CloseHandle(ldata->fileRef);
		ldata->fileRef = imInvalidHandleValue;
	}

	if (ldata)
	{
		WebMiereSettleHostMemory(ldata);
	}
}


static csSDK_int32
WebMiereFiletypeForPath(const prUTF16Char *path)
{
	if (path == NULL)
	{
		return WEBMIERE_FILETYPE_WEBM;
	}

	size_t len = 0;
	while (path[len] != 0)
	{
		len++;
	}

	if (len >= 4)
	{
		const prUTF16Char *ext = path + (len - 4);
		const int c1 = static_cast<int>(ext[1]) | 0x20;
		const int c2 = static_cast<int>(ext[2]) | 0x20;
		const int c3 = static_cast<int>(ext[3]) | 0x20;
		if (ext[0] == '.' && c1 == 'm' && c2 == 'k' && c3 == 'v')
		{
			return WEBMIERE_FILETYPE_MKV;
		}
	}

	return WEBMIERE_FILETYPE_WEBM;
}


namespace {
constexpr DWORD kWebMiereRuntimePathMax = 4096;

struct WebMiereRuntimeLoaderState
{
	bool					attempted;
	bool					ok;
	bool					logged;
	DWORD					error;
	int						moduleCount;
	int						dirCount;
	HMODULE					modules[10];
	DLL_DIRECTORY_COOKIE	dirCookies[2];
	wchar_t					errorPath[kWebMiereRuntimePathMax];
	wchar_t					errorMessage[1024];
	wchar_t					cudartPath[kWebMiereRuntimePathMax];
};

static std::mutex gRuntimeLoaderMutex;
static std::atomic<bool> gRuntimeLoadedFast{false};
static WebMiereRuntimeLoaderState gRuntimeLoaderState = {};

static bool
WebMiereCopyWide(wchar_t *dst, size_t dstCount, const wchar_t *src)
{
	if (dst == nullptr || dstCount == 0 || src == nullptr)
	{
		return false;
	}
	size_t i = 0;
	for (; i + 1 < dstCount && src[i] != 0; i++)
	{
		dst[i] = src[i];
	}
	dst[i] = 0;
	return src[i] == 0;
}


static bool
WebMiereAppendLeaf(const wchar_t *dir, const wchar_t *leaf, wchar_t *out, size_t outCount)
{
	if (!WebMiereCopyWide(out, outCount, dir))
	{
		return false;
	}
	size_t len = std::wcslen(out);
	if (len > 0 && out[len - 1] != L'\\' && out[len - 1] != L'/')
	{
		if (len + 1 >= outCount)
		{
			return false;
		}
		out[len++] = L'\\';
		out[len] = 0;
	}
	for (size_t i = 0; leaf[i] != 0; i++)
	{
		if (len + 1 >= outCount)
		{
			return false;
		}
		out[len++] = leaf[i];
		out[len] = 0;
	}
	return true;
}


static void
WebMiereFormatWin32Error(DWORD error, wchar_t *out, size_t outCount)
{
	if (out == nullptr || outCount == 0)
	{
		return;
	}
	out[0] = 0;
	const DWORD written = FormatMessageW(
		FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
		nullptr,
		error,
		0,
		out,
		static_cast<DWORD>(outCount),
		nullptr);
	if (written == 0)
	{
		std::swprintf(out, outCount, L"Win32 error %lu", static_cast<unsigned long>(error));
	}
}


static bool
WebMiereSetRuntimeFailure(WebMiereRuntimeLoaderState *state, const wchar_t *path, DWORD error)
{
	if (state == nullptr)
	{
		return false;
	}
	state->ok = false;
	state->error = error;
	WebMiereCopyWide(state->errorPath, kWebMiereRuntimePathMax, path ? path : L"");
	WebMiereFormatWin32Error(error, state->errorMessage, sizeof(state->errorMessage) / sizeof(state->errorMessage[0]));
	return false;
}


static void
WebMiereLogRuntimeFailureOnce(WebMiereRuntimeLoaderState *state)
{
	if (state == nullptr || state->logged)
	{
		return;
	}
	state->logged = true;

	wchar_t msg[8192] = {};
	std::swprintf(
		msg,
		sizeof(msg) / sizeof(msg[0]),
		L"WebMiere RuntimeLoader failed. path=\"%ls\" GetLastError=%lu message=\"%ls\"\r\n",
		state->errorPath,
		static_cast<unsigned long>(state->error),
		state->errorMessage);
	OutputDebugStringW(msg);
}


static bool
WebMiereGetPluginDirectory(wchar_t *pluginDir, size_t pluginDirCount, WebMiereRuntimeLoaderState *state)
{
	HMODULE module = nullptr;
	if (!GetModuleHandleExW(
			GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCWSTR>(&WebMiereGetPluginDirectory),
			&module))
	{
		return WebMiereSetRuntimeFailure(state, L"WebMiere.prm", GetLastError());
	}

	const DWORD len = GetModuleFileNameW(module, pluginDir, static_cast<DWORD>(pluginDirCount));
	if (len == 0)
	{
		return WebMiereSetRuntimeFailure(state, L"WebMiere.prm", GetLastError());
	}
	if (len >= pluginDirCount)
	{
		return WebMiereSetRuntimeFailure(state, L"WebMiere.prm", ERROR_INSUFFICIENT_BUFFER);
	}

	for (DWORD i = len; i > 0; i--)
	{
		if (pluginDir[i - 1] == L'\\' || pluginDir[i - 1] == L'/')
		{
			pluginDir[i - 1] = 0;
			return true;
		}
	}
	return WebMiereSetRuntimeFailure(state, pluginDir, ERROR_INVALID_NAME);
}


static bool
MinaReady()
{
	static constexpr wchar_t kMinaLeaf[] =
		L"assets\\licenses\\ARTWORK_POLICY.md";
	static constexpr unsigned char kMinaMark[] = {
		0xE4, 0x80, 0x86, 0xE7, 0x50, 0x25, 0xC3, 0x8C,
		0xA6, 0x7E, 0x1C, 0x62, 0x34, 0x18, 0x5A, 0x8A,
		0x10, 0x98, 0x5B, 0xD2, 0xE6, 0x6A, 0x39, 0x59,
		0x0A, 0x5E, 0xE6, 0x0B, 0xD0, 0xB0, 0xB0, 0xD7
	};
	static_assert(sizeof(kMinaMark) == 32);

	WebMiereRuntimeLoaderState scratchState = {};
	wchar_t pluginDir[kWebMiereRuntimePathMax] = {};
	wchar_t candidatePath[kWebMiereRuntimePathMax] = {};

	if (!WebMiereGetPluginDirectory(pluginDir, kWebMiereRuntimePathMax, &scratchState) ||
		!WebMiereAppendLeaf(
			pluginDir,
			kMinaLeaf,
			candidatePath,
			kWebMiereRuntimePathMax))
	{
		return false;
	}

	HANDLE file = CreateFileW(
		candidatePath,
		GENERIC_READ,
		FILE_SHARE_READ,
		nullptr,
		OPEN_EXISTING,
		FILE_ATTRIBUTE_NORMAL |
			FILE_FLAG_OPEN_REPARSE_POINT |
			FILE_FLAG_SEQUENTIAL_SCAN,
		nullptr);
	if (file == INVALID_HANDLE_VALUE)
	{
		return false;
	}

	BCRYPT_ALG_HANDLE algorithm = nullptr;
	BCRYPT_HASH_HANDLE hash = nullptr;
	bool ready = false;

	do
	{
		BY_HANDLE_FILE_INFORMATION information = {};
		if (!GetFileInformationByHandle(file, &information) ||
			(information.dwFileAttributes &
				(FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0)
		{
			break;
		}

		if (BCryptOpenAlgorithmProvider(
				&algorithm,
				BCRYPT_SHA256_ALGORITHM,
				nullptr,
				0) != 0 ||
			BCryptCreateHash(
				algorithm,
				&hash,
				nullptr,
				0,
				nullptr,
				0,
				0) != 0)
		{
			break;
		}

		// Keep a trailing CR for the next read so a split CRLF is one LF.
		unsigned char buffer[1024 + 1] = {};
		DWORD carry = 0;
		bool consumed = true;
		for (;;)
		{
			DWORD bytesRead = 0;
			if (!ReadFile(
					file,
					buffer + carry,
					static_cast<DWORD>(sizeof(buffer) - 1),
					&bytesRead,
					nullptr))
			{
				consumed = false;
				break;
			}
			const DWORD available = bytesRead + carry;
			carry = bytesRead > 0 && buffer[available - 1] == '\r' ? 1 : 0;
			const DWORD end = available - carry;
			DWORD written = 0;
			for (DWORD i = 0; i < end; ++i)
			{
				if (buffer[i] == '\r' && i + 1 < end && buffer[i + 1] == '\n')
					continue;
				buffer[written++] = buffer[i];
			}
			if (written && BCryptHashData(hash, buffer, written, 0) != 0)
			{
				consumed = false;
				break;
			}
			if (bytesRead == 0)
				break;
			if (carry)
				buffer[0] = '\r';
		}
		if (!consumed)
		{
			break;
		}

		unsigned char mark[sizeof(kMinaMark)] = {};
		if (BCryptFinishHash(
				hash,
				mark,
				static_cast<ULONG>(sizeof(mark)),
				0) != 0)
		{
			break;
		}

		ready = std::memcmp(mark, kMinaMark, sizeof(kMinaMark)) == 0;
	}
	while (false);

	if (hash != nullptr)
	{
		BCryptDestroyHash(hash);
	}
	if (algorithm != nullptr)
	{
		BCryptCloseAlgorithmProvider(algorithm, 0);
	}
	CloseHandle(file);
	return ready;
}


static bool
MinaReadyOnce()
{
	static std::once_flag once;
	static bool ready = false;

	std::call_once(once, []()
	{
		ready = MinaReady();
	});

	return ready;
}


static bool
WebMiereAddRuntimeDirectory(WebMiereRuntimeLoaderState *state, const wchar_t *path)
{
	DLL_DIRECTORY_COOKIE cookie = AddDllDirectory(path);
	if (cookie == nullptr)
	{
		return WebMiereSetRuntimeFailure(state, path, GetLastError());
	}
	if (state->dirCount < static_cast<int>(sizeof(state->dirCookies) / sizeof(state->dirCookies[0])))
	{
		state->dirCookies[state->dirCount++] = cookie;
	}
	return true;
}


static bool
WebMiereLoadRuntimeDll(WebMiereRuntimeLoaderState *state, const wchar_t *path)
{
	const DWORD flags =
		LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
		LOAD_LIBRARY_SEARCH_USER_DIRS |
		LOAD_LIBRARY_SEARCH_SYSTEM32;
	HMODULE module = LoadLibraryExW(path, nullptr, flags);
	if (module == nullptr)
	{
		return WebMiereSetRuntimeFailure(state, path, GetLastError());
	}
	if (state->moduleCount < static_cast<int>(sizeof(state->modules) / sizeof(state->modules[0])))
	{
		state->modules[state->moduleCount++] = module;
	}
	return true;
}


static bool
WebMiereLoadCudart(WebMiereRuntimeLoaderState *state, const wchar_t *nvidiaDir)
{
	HMODULE existing = GetModuleHandleW(L"cudart64_12.dll");
	if (existing != nullptr)
	{
		const DWORD len = GetModuleFileNameW(
			existing,
			state->cudartPath,
			static_cast<DWORD>(sizeof(state->cudartPath) / sizeof(state->cudartPath[0])));
		if (len == 0)
		{
			return WebMiereSetRuntimeFailure(state, L"cudart64_12.dll", GetLastError());
		}
		if (len >= sizeof(state->cudartPath) / sizeof(state->cudartPath[0]))
		{
			return WebMiereSetRuntimeFailure(state, L"cudart64_12.dll", ERROR_INSUFFICIENT_BUFFER);
		}
		return WebMiereLoadRuntimeDll(state, state->cudartPath);
	}

	wchar_t path[kWebMiereRuntimePathMax] = {};
	if (!WebMiereAppendLeaf(nvidiaDir, L"cudart64_12.dll", path, kWebMiereRuntimePathMax))
	{
		return WebMiereSetRuntimeFailure(state, nvidiaDir, ERROR_INSUFFICIENT_BUFFER);
	}
	if (!WebMiereLoadRuntimeDll(state, path))
	{
		return false;
	}
	WebMiereCopyWide(state->cudartPath, sizeof(state->cudartPath) / sizeof(state->cudartPath[0]), path);
	return true;
}


static bool
WebMiereLoadRuntimeDllFromDir(WebMiereRuntimeLoaderState *state, const wchar_t *dir, const wchar_t *name)
{
	wchar_t path[kWebMiereRuntimePathMax] = {};
	if (!WebMiereAppendLeaf(dir, name, path, kWebMiereRuntimePathMax))
	{
		return WebMiereSetRuntimeFailure(state, dir, ERROR_INSUFFICIENT_BUFFER);
	}
	return WebMiereLoadRuntimeDll(state, path);
}


static void
WebMiereReleaseRuntimeResourcesLocked(WebMiereRuntimeLoaderState *state)
{
	if (state == nullptr)
	{
		return;
	}

	static const char *const kDelayLoadedDlls[] = {
		"avformat-62.dll",
		"avcodec-62.dll",
		"swscale-9.dll",
		"swresample-6.dll",
		"avutil-60.dll",
		"nppig64_12.dll",
		"nppidei64_12.dll",
		"nppicc64_12.dll",
		"cudart64_12.dll"
	};
	for (const char *dllName : kDelayLoadedDlls)
	{
		__FUnloadDelayLoadedDLL2(dllName);
	}

	for (int i = state->moduleCount - 1; i >= 0; --i)
	{
		if (state->modules[i] != nullptr)
		{
			FreeLibrary(state->modules[i]);
			state->modules[i] = nullptr;
		}
	}
	state->moduleCount = 0;

	for (int i = state->dirCount - 1; i >= 0; --i)
	{
		if (state->dirCookies[i] != nullptr)
		{
			RemoveDllDirectory(state->dirCookies[i]);
			state->dirCookies[i] = nullptr;
		}
	}
	state->dirCount = 0;
	state->cudartPath[0] = 0;
}


static void
WebMiereLoadRuntimeLocked(WebMiereRuntimeLoaderState *state)
{
	state->attempted = true;
	state->ok = false;
	state->error = 0;
	state->errorPath[0] = 0;
	state->errorMessage[0] = 0;

	wchar_t pluginDir[kWebMiereRuntimePathMax] = {};
	wchar_t ffmpegDir[kWebMiereRuntimePathMax] = {};
	wchar_t nvidiaDir[kWebMiereRuntimePathMax] = {};

	if (!WebMiereGetPluginDirectory(pluginDir, kWebMiereRuntimePathMax, state) ||
		!WebMiereAppendLeaf(pluginDir, L"ffmpeg", ffmpegDir, kWebMiereRuntimePathMax) ||
		!WebMiereAppendLeaf(pluginDir, L"nvidia", nvidiaDir, kWebMiereRuntimePathMax))
	{
		if (state->error == 0)
		{
			WebMiereSetRuntimeFailure(state, pluginDir, ERROR_INSUFFICIENT_BUFFER);
		}
		return;
	}

	if (!WebMiereAddRuntimeDirectory(state, ffmpegDir) ||
		!WebMiereAddRuntimeDirectory(state, nvidiaDir) ||
		!WebMiereLoadCudart(state, nvidiaDir) ||
		!WebMiereLoadRuntimeDllFromDir(state, nvidiaDir, L"nppc64_12.dll") ||
		!WebMiereLoadRuntimeDllFromDir(state, nvidiaDir, L"nppicc64_12.dll") ||
		!WebMiereLoadRuntimeDllFromDir(state, nvidiaDir, L"nppidei64_12.dll") ||
		!WebMiereLoadRuntimeDllFromDir(state, nvidiaDir, L"nppig64_12.dll") ||
		!WebMiereLoadRuntimeDllFromDir(state, ffmpegDir, L"avutil-60.dll") ||
		!WebMiereLoadRuntimeDllFromDir(state, ffmpegDir, L"swresample-6.dll") ||
		!WebMiereLoadRuntimeDllFromDir(state, ffmpegDir, L"swscale-9.dll") ||
		!WebMiereLoadRuntimeDllFromDir(state, ffmpegDir, L"avcodec-62.dll") ||
		!WebMiereLoadRuntimeDllFromDir(state, ffmpegDir, L"avformat-62.dll"))
	{
		WebMiereReleaseRuntimeResourcesLocked(state);
		return;
	}

	state->ok = true;
}


static bool
WebMiereEnsureRuntimeLoaded()
{
	if (gRuntimeLoadedFast.load(std::memory_order_acquire))
	{
		return true;
	}

	std::lock_guard<std::mutex> lock(gRuntimeLoaderMutex);
	if (!gRuntimeLoaderState.attempted)
	{
		WebMiereLoadRuntimeLocked(&gRuntimeLoaderState);
		if (gRuntimeLoaderState.ok)
		{
			gRuntimeLoadedFast.store(true, std::memory_order_release);
		}
	}
	if (!gRuntimeLoaderState.ok)
	{
		WebMiereLogRuntimeFailureOnce(&gRuntimeLoaderState);
		return false;
	}
	return true;
}


static void
WebMiereUnloadRuntime()
{
	std::lock_guard<std::mutex> lock(gRuntimeLoaderMutex);
	gRuntimeLoadedFast.store(false, std::memory_order_release);
	WebMiereReleaseRuntimeResourcesLocked(&gRuntimeLoaderState);
	gRuntimeLoaderState.attempted = false;
	gRuntimeLoaderState.ok = false;
	gRuntimeLoaderState.logged = false;
	gRuntimeLoaderState.error = 0;
	gRuntimeLoaderState.errorPath[0] = 0;
	gRuntimeLoaderState.errorMessage[0] = 0;
}
}


PREMPLUGENTRY DllExport xImportEntry(
	csSDK_int32		selector,
	imStdParms		*stdParms,
	void			*param1,
	void			*param2)
{
	try
	{
		if (selector == imShutdown)
		{
			return SDKShutdown(stdParms);
		}

		if (!MinaReadyOnce())
		{
			return imOtherErr;
		}

		if (!WebMiereEnsureRuntimeLoaded())
		{
			return imOtherErr;
		}

		prMALError result = imUnsupported;

		switch (selector)
		{
			case imInit:
				result = SDKInit(stdParms,
								  reinterpret_cast<imImportInfoRec*>(param1));
				break;

			case imGetIndFormat:
				result = SDKGetIndFormat(stdParms,
										 reinterpret_cast<csSDK_size_t>(param1),
										 reinterpret_cast<imIndFormatRec*>(param2));
				break;

			case imGetIndPixelFormat:
				result = SDKGetIndPixelFormat(stdParms,
											  reinterpret_cast<csSDK_size_t>(param1),
											  reinterpret_cast<imIndPixelFormatRec*>(param2));
				break;


			case imGetSupports8:
				result = malSupports8;
				break;

			case imGetInfo8:
				result = SDKGetInfo8(stdParms,
									 reinterpret_cast<imFileAccessRec8*>(param1),
									 reinterpret_cast<imFileInfoRec8*>(param2));
				break;

			case imOpenFile8:
				result = SDKOpenFile8(stdParms,
									  reinterpret_cast<imFileRef*>(param1),
									  reinterpret_cast<imFileOpenRec8*>(param2));
				break;

			case imQuietFile:
				result = SDKQuietFile(stdParms,
									  reinterpret_cast<imFileRef*>(param1),
									  param2);
				break;

			case imCloseFile:
				result = SDKCloseFile(stdParms,
									  reinterpret_cast<imFileRef*>(param1),
									  param2);
				break;

			case imGetPreferredFrameSize:
				result = SDKPreferredFrameSize(stdParms,
											   reinterpret_cast<imPreferredFrameSizeRec*>(param1));
				break;

			case imGetSourceVideo:
				result = SDKGetSourceVideo(stdParms,
										   reinterpret_cast<imFileRef>(param1),
										   reinterpret_cast<imSourceVideoRec*>(param2));
				break;

			case imImportAudio7:
				result = SDKImportAudio7(stdParms,
										 reinterpret_cast<imFileRef>(param1),
										 reinterpret_cast<imImportAudioRec7*>(param2));
				break;

			case imResetSequentialAudio:
				result = SDKResetSequentialAudio(stdParms,
												 reinterpret_cast<imFileRef>(param1),
												 reinterpret_cast<imImportAudioRec7*>(param2));
				break;

			case imGetSequentialAudio:
				result = SDKGetSequentialAudio(stdParms,
											   reinterpret_cast<imFileRef>(param1),
											   reinterpret_cast<imImportAudioRec7*>(param2));
				break;


			case imGetAudioChannelLayout:
				result = imUnsupported;
				break;

			default:
				result = imUnsupported;
				break;
		}

		return result;
	}
	catch (const std::bad_alloc&)
	{
		return imMemErr;
	}
	catch (...)
	{
		return imOtherErr;
	}
}


static bool
IsAfterEffectsHost(const imStdParms& stdParms)
{
	if (!stdParms.piSuites || !stdParms.piSuites->utilFuncs ||
		!stdParms.piSuites->utilFuncs->getSPBasicSuite)
	{
		return false;
	}

	SPBasicSuite *basic = stdParms.piSuites->utilFuncs->getSPBasicSuite();
	if (!basic || !basic->AcquireSuite || !basic->ReleaseSuite)
	{
		return false;
	}

	const void *suite = nullptr;
	if (basic->AcquireSuite(kPrSDKAppInfoSuite, kPrSDKAppInfoSuiteVersion, &suite) != kSPNoError)
	{
		return false;
	}

	const auto *appInfo = static_cast<const PrSDKAppInfoSuite*>(suite);
	csSDK_uint32 hostID = 0;
	const bool isAfterEffects = appInfo && appInfo->GetAppInfo &&
		appInfo->GetAppInfo(PrSDKAppInfoSuite::kAppInfo_AppFourCC, &hostID) == suiteError_NoError &&
		hostID == kAppAfterEffects;
	basic->ReleaseSuite(kPrSDKAppInfoSuite, kPrSDKAppInfoSuiteVersion);
	return isAfterEffects;
}


static prMALError
SDKInit(
	imStdParms		*stdParms,
	imImportInfoRec	*importInfo)
{
	if (stdParms == NULL || importInfo == NULL)
	{
		return imOtherErr;
	}

	importInfo->canSave				= kPrFalse;
	importInfo->canDelete			= kPrFalse;
	importInfo->canCalcSizes		= kPrFalse;
	importInfo->canTrim				= kPrFalse;
	importInfo->noFile				= kPrFalse;
	importInfo->hasSetup			= kPrFalse;
	importInfo->setupOnDblClk		= kPrFalse;
	importInfo->dontCache			= kPrFalse;
	importInfo->keepLoaded			= kPrFalse;

	// 224 = Feb. 24, the birthday of Mina, KawaiiEngine's official mascot.
	importInfo->priority			= IsAfterEffectsHost(*stdParms) ? 37 : 224;


	if (stdParms->imInterfaceVer >= IMPORTMOD_VERSION_6)
	{
		importInfo->avoidAudioConform = kPrTrue;
	}

	return imIsCacheable;
}


static prMALError
SDKShutdown(imStdParms *stdParms)
{
	(void)stdParms;
	WebMiereUnloadRuntime();
	return malNoError;
}


static prMALError
SDKGetIndFormat(
	imStdParms		*stdParms,
	csSDK_size_t	index,
	imIndFormatRec	*formatRec)
{
	(void)stdParms;
	if (formatRec == NULL)
	{
		return imOtherErr;
	}
	prMALError	result			= malNoError;

	switch (index)
	{
		case 0:
		{
			std::memset(formatRec, 0, sizeof(*formatRec));
			formatRec->filetype			= WEBMIERE_FILETYPE_WEBM;
			formatRec->canWriteTimecode	= kPrFalse;
			formatRec->canWriteMetaData	= kPrFalse;
			formatRec->flags			= xfCanImport | xfCanOpen | xfIsMovie;
			strcpy_s(formatRec->FormatName,      sizeof(formatRec->FormatName),      WEBMIERE_FORMAT_NAME_WEBM);
			strcpy_s(formatRec->FormatShortName, sizeof(formatRec->FormatShortName), WEBMIERE_FORMAT_SHORT_WEBM);
			static const char kWebmExt[] = "webm\0"; // includes double-NUL terminator
			std::memcpy(formatRec->PlatformExtension, kWebmExt, sizeof(kWebmExt));
			break;
		}

		case 1:
		{
			std::memset(formatRec, 0, sizeof(*formatRec));
			formatRec->filetype			= WEBMIERE_FILETYPE_MKV;
			formatRec->canWriteTimecode	= kPrFalse;
			formatRec->canWriteMetaData	= kPrFalse;
			formatRec->flags			= xfCanImport | xfCanOpen | xfIsMovie;
			strcpy_s(formatRec->FormatName,      sizeof(formatRec->FormatName),      WEBMIERE_FORMAT_NAME_MKV);
			strcpy_s(formatRec->FormatShortName, sizeof(formatRec->FormatShortName), WEBMIERE_FORMAT_SHORT_MKV);
			static const char kMkvExt[] = "mkv\0"; // includes double-NUL terminator
			std::memcpy(formatRec->PlatformExtension, kMkvExt, sizeof(kMkvExt));
			break;
		}

		default:
			result = imBadFormatIndex;
			break;
	}


	return result;
}


static void
AppendPixelFormatUnique(PrPixelFormat *list, csSDK_size_t *count, PrPixelFormat fmt)
{
	for (csSDK_size_t i = 0; i < *count; i++)
	{
		if (list[i] == fmt)
		{
			return;
		}
	}
	list[(*count)++] = fmt;
}


static prMALError
SDKGetIndPixelFormat(
	imStdParms			*stdParms,
	csSDK_size_t		index,
	imIndPixelFormatRec	*pixelFormatRec)
{
	if (pixelFormatRec == NULL)
	{
		return imOtherErr;
	}
	prMALError result = malNoError;


	WebMiereHandleLock handleLock(stdParms, reinterpret_cast<ImporterLocalRecH>(pixelFormatRec->privatedata));
	ImporterLocalRecP ldata = handleLock.IsValid() ? handleLock.Get() : NULL;
	if (ldata != NULL && ldata->hasAlpha)
	{
		if (index != 0) return imBadFormatIndex;
		pixelFormatRec->outPixelFormat = PrPixelFormat_BGRA_4444_8u;
		return malNoError;
	}

	const bool canReturnYuv420p =
		(ldata == NULL) ||
		(!ldata->hasAlpha &&
		 ldata->PPix2Suite != NULL &&
		 WebMiereIsValidYuv420Size(ldata->width, ldata->height));

	PrPixelFormat formats[3];
	csSDK_size_t  count = 0;


#if WEBMIERE_ENABLE_YUV420P_RETURN && WEBMIERE_PREFER_YUV420P_RETURN
	if (canReturnYuv420p)
	{
		AppendPixelFormatUnique(formats, &count, PrPixelFormat_YUV_420_MPEG4_FRAME_PICTURE_PLANAR_8u_709);
	}
#endif


	AppendPixelFormatUnique(formats, &count, PrPixelFormat_BGRA_4444_8u);
#if WEBMIERE_ENABLE_YUV420P_RETURN
	if (canReturnYuv420p)
	{
		AppendPixelFormatUnique(formats, &count, PrPixelFormat_YUV_420_MPEG4_FRAME_PICTURE_PLANAR_8u_709);
	}
#endif

	if (index < count)
	{
		pixelFormatRec->outPixelFormat = formats[index];
	}
	else
	{
		result = imBadFormatIndex;
	}

	return result;
}


static prMALError
SDKGetInfo8(
	imStdParms			*stdParms,
	imFileAccessRec8	*fileAccessInfo8,
	imFileInfoRec8		*fileInfo8)
{
	prMALError			result		= malNoError;
	ImporterLocalRecH	ldataH		= NULL;
	bool				freshAlloc	= false;

	if (!WebMiereHasRequiredSuites(stdParms) ||
		fileAccessInfo8 == NULL || fileInfo8 == NULL ||
		fileAccessInfo8->filepath == NULL)
	{
		return imOtherErr;
	}
	WebMiereResetFileInfoStreamFields(fileInfo8);

	MediaProbeInfo	probe;
	std::string		probeErr;
	if (!ProbeMedia(fileAccessInfo8->filepath, &probe, &probeErr))
	{
		return imBadFile;
	}
	const int premiereStreamCount = (probe.audioStreamCount > 0) ? probe.audioStreamCount : 1;
	if (fileInfo8->streamIdx < 0 || fileInfo8->streamIdx >= premiereStreamCount)
	{
		return imBadStreamIndex;
	}

	if (probe.videoCodec != WEBMIERE_CODEC_VP9 &&
		probe.videoCodec != WEBMIERE_CODEC_AV1)
	{
		return imBadFile;
	}

	if (stdParms->imInterfaceVer >= IMPORTMOD_VERSION_6)
	{
		fileInfo8->accessModes = kSeparateSequentialAudio;
	}
	else
	{
		fileInfo8->accessModes = kRandomAccessImport;
	}
	fileInfo8->hasDataRate						= kPrFalse;


	if (fileInfo8->privatedata)
	{
		ldataH = reinterpret_cast<ImporterLocalRecH>(fileInfo8->privatedata);
	}
	else
	{
		ldataH = reinterpret_cast<ImporterLocalRecH>(
			stdParms->piSuites->memFuncs->newHandle(sizeof(ImporterLocalRec)));
		if (ldataH == NULL)
		{
			return imMemErr;
		}
		fileInfo8->privatedata = reinterpret_cast<void*>(ldataH);
		freshAlloc = true;
	}

	WebMiereHandleLock handleLock(stdParms, ldataH);
	if (!handleLock.IsValid())
	{
		if (freshAlloc)
		{
			handleLock.Unlock();
			WebMiereDisposePrivateDataHandle(stdParms, ldataH, &fileInfo8->privatedata);
		}
		return imMemErr;
	}
	ImporterLocalRecP ldata = handleLock.Get();


	if (freshAlloc)
	{
		std::memset(ldata, 0, sizeof(ImporterLocalRec));
		ldata->fileRef = imInvalidHandleValue;
	}
	else if (ldata->premiereStreamIdx != fileInfo8->streamIdx)
	{
		return imBadFile;
	}
	if (!WebMiereEnsureLocks(ldata))
	{
		if (freshAlloc)
		{
			handleLock.Unlock();
			WebMiereDisposePrivateDataHandle(stdParms, ldataH, &fileInfo8->privatedata);
		}
		return imMemErr;
	}

	if (!WebMiereAcquireCoreSuites(stdParms, ldata))
	{
		if (freshAlloc)
		{
			WebMiereReleaseSuites(ldata);
			WebMiereFreeLocks(ldataH);
			handleLock.Unlock();
			WebMiereDisposePrivateDataHandle(stdParms, ldataH, &fileInfo8->privatedata);
		}
		return imOtherErr;
	}

	WebMiereHostMemorySyncGuard memSync;
	if (!freshAlloc) memSync.Attach(ldata);
	const auto source = WebMiereSourceInfo(fileAccessInfo8->filepath);
	if (!WebMiereApplyProbeStreamMapping(ldata, probe, fileInfo8->streamIdx,
		fileAccessInfo8->filepath, source))
	{
		if (freshAlloc)
		{
			WebMiereReleaseSuites(ldata);
			WebMiereFreeLocks(ldataH);
			handleLock.Unlock();
			WebMiereDisposePrivateDataHandle(stdParms, ldataH, &fileInfo8->privatedata);
		}
		return imBadFile;
	}
	if (!WebMiereEnsureFrameRatePrTime(ldata))
	{
		if (freshAlloc)
		{
			WebMiereReleaseSuites(ldata);
			WebMiereFreeLocks(ldataH);
			handleLock.Unlock();
			WebMiereDisposePrivateDataHandle(stdParms, ldataH, &fileInfo8->privatedata);
		}
		return imBadFile;
	}

	if (fileInfo8->vidInfo.importerID != 0)
	{
		ldata->importerID = fileInfo8->vidInfo.importerID;
	}
	WebMiereConfigureHostMemoryAccount(ldata, static_cast<csSDK_uint32>(ldata->importerID));


	if (ldata->hasVideo)
	{
		fileInfo8->hasVideo					= kPrTrue;
		fileInfo8->vidInfo.subType			= WebMiereVideoSubTypeForCodec(probe.videoCodec);
		fileInfo8->vidInfo.imageWidth		= ldata->width;
		fileInfo8->vidInfo.imageHeight		= ldata->height;
		fileInfo8->vidInfo.depth			= 32;
		fileInfo8->vidInfo.fieldType		= prFieldsNone;
		fileInfo8->vidInfo.alphaType		= ldata->hasAlpha ? alphaStraight : alphaNone;
		fileInfo8->vidInfo.pixelAspectNum	= 1;
		fileInfo8->vidInfo.pixelAspectDen	= 1;
		fileInfo8->vidInfo.supportsAsyncIO			= kPrFalse;
		fileInfo8->vidInfo.supportsGetSourceVideo	= kPrTrue;
		fileInfo8->vidInfo.hasPulldown				= kPrFalse;
		fileInfo8->vidScale					= ldata->frameRateScale;
		fileInfo8->vidSampleSize			= ldata->frameRateSampleSize;

		const csSDK_int64 numFrames = ldata->numFrames;
		const csSDK_int64 sampleSize = static_cast<csSDK_int64>(fileInfo8->vidSampleSize);
		csSDK_int64 legacyVidDuration = 0;
		if (numFrames > 0 && sampleSize > 0)
		{
			const csSDK_int64 maxDuration = (std::numeric_limits<csSDK_int64>::max)();
			legacyVidDuration = (numFrames > maxDuration / sampleSize)
				? maxDuration
				: numFrames * sampleSize;
		}
		fileInfo8->vidDuration =
			(legacyVidDuration > static_cast<csSDK_int64>((std::numeric_limits<csSDK_int32>::max)()))
				? (std::numeric_limits<csSDK_int32>::max)()
				: static_cast<csSDK_int32>(legacyVidDuration);
		fileInfo8->vidDurationInFrames = ldata->numFrames;
	}


	if (ldata->hasAudio)
	{
		fileInfo8->hasAudio				= kPrTrue;
		fileInfo8->audInfo.numChannels	= ldata->audio.channels;
		fileInfo8->audInfo.sampleRate	= static_cast<float>(ldata->audio.sampleRate);
		fileInfo8->audInfo.sampleType	= kPrAudioSampleType_Compressed;
		fileInfo8->audDuration			= ldata->audio.sourceSampleFrames;
	}

	if (premiereStreamCount > 1)
	{
		if (fileInfo8->streamIdx == 0)
		{
			fileInfo8->streamsAsComp = kPrFalse;
		}
		result = (fileInfo8->streamIdx == premiereStreamCount - 1)
			? imBadStreamIndex
			: imIterateStreams;
	}

	return result;
}


static prMALError
SDKOpenFile8(
	imStdParms		*stdParms,
	imFileRef		*fileRef,
	imFileOpenRec8	*fileOpenRec8)
{
	prMALError			result		= malNoError;
	ImporterLocalRecH	ldataH		= NULL;
	bool				freshAlloc	= false;

	if (!WebMiereHasMemoryFuncs(stdParms) ||
		fileRef == NULL || fileOpenRec8 == NULL ||
		fileOpenRec8->fileinfo.filepath == NULL)
	{
		return imOtherErr;
	}

	*fileRef = imInvalidHandleValue;
	fileOpenRec8->fileinfo.fileref = imInvalidHandleValue;
	fileOpenRec8->outExtraMemoryUsage = 0;

	if (fileOpenRec8->privatedata)
	{
		ldataH = reinterpret_cast<ImporterLocalRecH>(fileOpenRec8->privatedata);
	}
	else
	{
		ldataH = reinterpret_cast<ImporterLocalRecH>(
			stdParms->piSuites->memFuncs->newHandle(sizeof(ImporterLocalRec)));
		if (ldataH == NULL)
		{
			return imMemErr;
		}
		fileOpenRec8->privatedata = reinterpret_cast<void*>(ldataH);
		freshAlloc = true;
	}

	WebMiereHandleLock handleLock(stdParms, ldataH);
	if (!handleLock.IsValid())
	{
		if (freshAlloc)
		{
			handleLock.Unlock();
			WebMiereDisposePrivateDataHandle(stdParms, ldataH, &fileOpenRec8->privatedata);
		}
		return imMemErr;
	}
	ImporterLocalRecP ldata = handleLock.Get();

	if (freshAlloc)
	{
		std::memset(ldata, 0, sizeof(ImporterLocalRec));
		ldata->fileRef = imInvalidHandleValue;
		ldata->premiereStreamIdx = fileOpenRec8->inStreamIdx;
		ldata->hasVideo = (fileOpenRec8->inStreamIdx == 0) ? kPrTrue : kPrFalse;
	}
	if (!WebMiereEnsureLocks(ldata))
	{
		if (freshAlloc)
		{
			handleLock.Unlock();
			WebMiereDisposePrivateDataHandle(stdParms, ldataH, &fileOpenRec8->privatedata);
		}
		return imMemErr;
	}
	if (ldata->premiereStreamIdx != fileOpenRec8->inStreamIdx)
	{
		if (freshAlloc)
		{
			WebMiereFreeLocks(ldataH);
			handleLock.Unlock();
			WebMiereDisposePrivateDataHandle(stdParms, ldataH, &fileOpenRec8->privatedata);
		}
		return imBadFile;
	}

	if (!freshAlloc)
	{
		ReleaseOpenResources(ldata, NULL);
	}


	DWORD desiredAccess = 0;
	DWORD shareMode = FILE_SHARE_READ;
	if (fileOpenRec8->inReadWrite == kPrOpenFileAccess_ReadOnly)
	{
		desiredAccess = GENERIC_READ;
		shareMode = FILE_SHARE_READ | FILE_SHARE_WRITE;
	}
	else if (fileOpenRec8->inReadWrite == kPrOpenFileAccess_ReadWrite)
	{
		desiredAccess = GENERIC_READ | GENERIC_WRITE;
		shareMode = FILE_SHARE_READ;
	}
	else
	{
		if (freshAlloc)
		{
			WebMiereFreeLocks(ldataH);
			handleLock.Unlock();
			WebMiereDisposePrivateDataHandle(stdParms, ldataH, &fileOpenRec8->privatedata);
		}
		*fileRef = imInvalidHandleValue;
		fileOpenRec8->fileinfo.fileref = imInvalidHandleValue;
		return imFileOpenFailed;
	}

	HANDLE h = CreateFileW(
		fileOpenRec8->fileinfo.filepath,
		desiredAccess,
		shareMode,
		NULL,
		OPEN_EXISTING,
		FILE_ATTRIBUTE_NORMAL,
		NULL);

	if (h == imInvalidHandleValue)
	{
		const DWORD openErr = GetLastError();
		if (freshAlloc)
		{
			WebMiereFreeLocks(ldataH);
			handleLock.Unlock();
			WebMiereDisposePrivateDataHandle(stdParms, ldataH, &fileOpenRec8->privatedata);
		}
		*fileRef = imInvalidHandleValue;
		fileOpenRec8->fileinfo.fileref = imInvalidHandleValue;
		return (openErr == ERROR_SHARING_VIOLATION || openErr == ERROR_LOCK_VIOLATION)
			? imFileShareViolation
			: imFileOpenFailed;
	}

	ldata->fileRef					= h;
	*fileRef						= h;
	fileOpenRec8->fileinfo.fileref	= h;
	fileOpenRec8->fileinfo.filetype	= WebMiereFiletypeForPath(fileOpenRec8->fileinfo.filepath);
	fileOpenRec8->outExtraMemoryUsage = 0;

	// Re-probe on AAC reopen so an old timestamp grid cannot be reused
	// across a quiet/relink cycle. No PCM or per-AU index is built here.
	const auto source = WebMiereSourceInfo(h);
	if (freshAlloc || ldata->audio.codec == WEBMIERE_CODEC_AAC ||
		!WebMiereSameSource(*ldata, source, fileOpenRec8->fileinfo.filepath) ||
		std::wcscmp(ldata->filePath, fileOpenRec8->fileinfo.filepath) != 0)
	{
		MediaProbeInfo probe;
		std::string probeErr;
		if (!ProbeMedia(fileOpenRec8->fileinfo.filepath, &probe, &probeErr) ||
			!WebMiereApplyProbeStreamMapping(ldata, probe, fileOpenRec8->inStreamIdx,
				fileOpenRec8->fileinfo.filepath, source))
		{
			ReleaseOpenResources(ldata, fileRef);
			ldata->fileRef					= imInvalidHandleValue;
			*fileRef						= imInvalidHandleValue;
			fileOpenRec8->fileinfo.fileref	= imInvalidHandleValue;
			if (freshAlloc)
			{
				WebMiereFreeLocks(ldataH);
				handleLock.Unlock();
				WebMiereDisposePrivateDataHandle(stdParms, ldataH, &fileOpenRec8->privatedata);
			}
			return imBadFile;
		}
	}

	if (fileOpenRec8->inImporterID != 0)
	{
		ldata->importerID = fileOpenRec8->inImporterID;
	}
	if (!WebMiereAcquireCoreSuites(stdParms, ldata))
	{
		ReleaseOpenResources(ldata, fileRef);
		ldata->fileRef					= imInvalidHandleValue;
		*fileRef						= imInvalidHandleValue;
		fileOpenRec8->fileinfo.fileref	= imInvalidHandleValue;
		fileOpenRec8->outExtraMemoryUsage = 0;
		if (freshAlloc)
		{
			WebMiereReleaseSuites(ldata);
			WebMiereFreeLocks(ldataH);
			handleLock.Unlock();
			WebMiereDisposePrivateDataHandle(stdParms, ldataH, &fileOpenRec8->privatedata);
		}
		return imOtherErr;
	}
	if (ldata->frameRatePrTime <= 0 && !WebMiereEnsureFrameRatePrTime(ldata))
	{
		ReleaseOpenResources(ldata, fileRef);
		ldata->fileRef					= imInvalidHandleValue;
		*fileRef						= imInvalidHandleValue;
		fileOpenRec8->fileinfo.fileref	= imInvalidHandleValue;
		fileOpenRec8->outExtraMemoryUsage = 0;
		if (freshAlloc)
		{
			WebMiereReleaseSuites(ldata);
			WebMiereFreeLocks(ldataH);
			handleLock.Unlock();
			WebMiereDisposePrivateDataHandle(stdParms, ldataH, &fileOpenRec8->privatedata);
		}
		return imBadFile;
	}
	WebMiereConfigureHostMemoryAccount(ldata, static_cast<csSDK_uint32>(ldata->importerID));


	VideoDecoder *openedDecoder = NULL;
	if (ldata->hasVideo)
	{
		openedDecoder = EnsureDecoder(ldataH);
	}
	if (ldata->hasVideo && openedDecoder == NULL)
	{
		ReleaseOpenResources(ldata, fileRef);
		ldata->fileRef					= imInvalidHandleValue;
		*fileRef						= imInvalidHandleValue;
		fileOpenRec8->fileinfo.fileref	= imInvalidHandleValue;
		fileOpenRec8->outExtraMemoryUsage = 0;
		if (freshAlloc)
		{
			WebMiereReleaseSuites(ldata);
			WebMiereFreeLocks(ldataH);
			handleLock.Unlock();
			WebMiereDisposePrivateDataHandle(stdParms, ldataH, &fileOpenRec8->privatedata);
		}
		return imBadFile;
	}
	if (openedDecoder != NULL) ldata->hasAlpha = openedDecoder->HasAlpha();
	if (ldata->hasVideo && !WebMiereIsValidVideoSize(ldata->width, ldata->height))
	{
		ldata->width  = openedDecoder->Width();
		ldata->height = openedDecoder->Height();
	}


	if (ldata->hasAudio && EnsureAudioDecoder(ldataH) == NULL)
	{
		ReleaseOpenResources(ldata, fileRef);
		ldata->fileRef					= imInvalidHandleValue;
		*fileRef						= imInvalidHandleValue;
		fileOpenRec8->fileinfo.fileref	= imInvalidHandleValue;
		fileOpenRec8->outExtraMemoryUsage = 0;
		if (freshAlloc)
		{
			WebMiereReleaseSuites(ldata);
			WebMiereFreeLocks(ldataH);
			handleLock.Unlock();
			WebMiereDisposePrivateDataHandle(stdParms, ldataH, &fileOpenRec8->privatedata);
		}
		return imBadFile;
	}

	const csSDK_int32 maxOpenFileCount =
		1 +
		(ldata->hasVideo ? 2 : 0) +
		(ldata->hasAudio ? 2 : 0);
	const csSDK_uint32 effectiveImporterID =
		(fileOpenRec8->inImporterID != 0)
			? static_cast<csSDK_uint32>(fileOpenRec8->inImporterID)
			: static_cast<csSDK_uint32>(ldata->importerID);
	if (!WebMiereSetImporterStreamFileCount(
			stdParms,
			effectiveImporterID,
			fileOpenRec8->inStreamIdx,
			maxOpenFileCount))
	{
		ReleaseOpenResources(ldata, fileRef);
		ldata->fileRef					= imInvalidHandleValue;
		*fileRef						= imInvalidHandleValue;
		fileOpenRec8->fileinfo.fileref	= imInvalidHandleValue;
		fileOpenRec8->outExtraMemoryUsage = 0;
		if (freshAlloc)
		{
			WebMiereReleaseSuites(ldata);
			WebMiereFreeLocks(ldataH);
			handleLock.Unlock();
			WebMiereDisposePrivateDataHandle(stdParms, ldataH, &fileOpenRec8->privatedata);
		}
		return imOtherErr;
	}

	csSDK_size_t extraMemoryUsage = 0;
	if (ldata->hasVideo && openedDecoder != NULL)
	{
		extraMemoryUsage += openedDecoder->EstimateOpenHostMemoryBytes();
	}
	if (ldata->hasAudio && ldata->audioDecoder != NULL)
	{
		extraMemoryUsage += ldata->audioDecoder->EstimateOpenHostMemoryBytes();
	}
	fileOpenRec8->outExtraMemoryUsage = extraMemoryUsage;

	return result;
}


static prMALError
SDKQuietFile(
	imStdParms	*stdParms,
	imFileRef	*fileRef,
	void		*privateData)
{
	if (!WebMiereHasMemoryFuncs(stdParms))
	{
		return imOtherErr;
	}
	ImporterLocalRecH ldataH = reinterpret_cast<ImporterLocalRecH>(privateData);

	WebMiereHandleLock handleLock(stdParms, ldataH);
	ReleaseOpenResources(handleLock.Get(), fileRef);

	return malNoError;
}


static prMALError
SDKCloseFile(
	imStdParms	*stdParms,
	imFileRef	*fileRef,
	void		*privateData)
{
	if (!WebMiereHasMemoryFuncs(stdParms))
	{
		return imOtherErr;
	}
	ImporterLocalRecH ldataH = reinterpret_cast<ImporterLocalRecH>(privateData);

	WebMiereHandleLock handleLock(stdParms, ldataH);
	ImporterLocalRecP ldata = handleLock.Get();
	ReleaseOpenResources(ldata, fileRef);

	if (ldata)
	{
		WebMiereReleaseSuites(ldata);
		WebMiereFreeLocks(ldataH);

		handleLock.Unlock();
		stdParms->piSuites->memFuncs->disposeHandle(reinterpret_cast<char**>(ldataH));
	}

	return malNoError;
}


static prMALError
SDKPreferredFrameSize(
	imStdParms				*stdParms,
	imPreferredFrameSizeRec	*preferredFrameSizeRec)
{
	if (!WebMiereHasMemoryFuncs(stdParms) || preferredFrameSizeRec == NULL)
	{
		return imOtherErr;
	}
	preferredFrameSizeRec->outWidth  = 0;
	preferredFrameSizeRec->outHeight = 0;

	ImporterLocalRecH	ldataH	= reinterpret_cast<ImporterLocalRecH>(preferredFrameSizeRec->inPrivateData);

	WebMiereHandleLock handleLock(stdParms, ldataH);
	ImporterLocalRecP ldata = handleLock.Get();
	if (ldata == NULL || !ldata->hasVideo || !WebMiereIsValidVideoSize(ldata->width, ldata->height))
	{
		return imOtherErr;
	}

	const PrPixelFormat reqFmt = preferredFrameSizeRec->inPixelFormat;
	const bool isBgra = (reqFmt == 0 || reqFmt == PrPixelFormat_BGRA_4444_8u);
#if WEBMIERE_ENABLE_YUV420P_RETURN
	const bool isYuv = (reqFmt == PrPixelFormat_YUV_420_MPEG4_FRAME_PICTURE_PLANAR_8u_709);
#else
	const bool isYuv = false;
#endif

	if (isYuv)
	{
		if (ldata->hasAlpha ||
			ldata->PPix2Suite == NULL ||
			!WebMiereIsValidYuv420Size(ldata->width, ldata->height))
		{
			return imOtherErr;
		}
	}
	else if (!isBgra)
	{
		return imOtherErr;
	}

	struct PreferredSize { csSDK_int32 w; csSDK_int32 h; };
	PreferredSize sizes[8] = {};
	csSDK_int32 count = 0;
	sizes[count++] = { ldata->width, ldata->height };

	// GPU downscaling (ResizeAlpha709 CUDA kernel) accelerates BGRA VP9 alpha clips
	// when source dimensions are valid NV12/4:2:0 sizes.
	if (isBgra && ldata->hasAlpha && WebMiereIsValidYuv420Size(ldata->width, ldata->height))
	{
		static const csSDK_int32 kDivisors[] = { 2, 3, 4, 8, 16 };
		constexpr csSDK_int32 kMinPreferredWidth  = 64;
		constexpr csSDK_int32 kMinPreferredHeight = 36;
		constexpr csSDK_int32 kMaxGpuReduction    = 32;
		for (csSDK_int32 div : kDivisors)
		{
			if ((ldata->width % div) != 0 || (ldata->height % div) != 0)
			{
				continue;
			}
			const csSDK_int32 w = ldata->width / div;
			const csSDK_int32 h = ldata->height / div;
			if (w < kMinPreferredWidth || h < kMinPreferredHeight ||
				!WebMiereIsValidVideoSize(w, h) ||
				ldata->width > kMaxGpuReduction * w ||
				ldata->height > kMaxGpuReduction * h)
			{
				continue;
			}
			sizes[count++] = { w, h };
		}
	}

	if (preferredFrameSizeRec->inIndex < 0 || preferredFrameSizeRec->inIndex >= count)
	{
		return imOtherErr;
	}

	preferredFrameSizeRec->outWidth  = sizes[preferredFrameSizeRec->inIndex].w;
	preferredFrameSizeRec->outHeight = sizes[preferredFrameSizeRec->inIndex].h;
	return (preferredFrameSizeRec->inIndex + 1 < count) ? imIterateFrameSizes : malNoError;
}


static prMALError
SDKGetSourceVideo(
	imStdParms			*stdParms,
	imFileRef			fileRef,
	imSourceVideoRec	*sourceVideoRec)
{
	prMALError			result	= malNoError;
	if (!WebMiereHasMemoryFuncs(stdParms) || sourceVideoRec == NULL)
	{
		return imOtherErr;
	}
	ImporterLocalRecH	ldataH	= reinterpret_cast<ImporterLocalRecH>(sourceVideoRec->inPrivateData);

	WebMiereHostMemorySyncGuard memSync;
	WebMiereHandleLock handleLock(stdParms, ldataH);
	ImporterLocalRecP ldata = handleLock.Get();
	if (ldata == NULL)
	{
		return imOtherErr;
	}
	if (!ldata->hasVideo)
	{
		return imOtherErr;
	}
	if (!WebMiereEnsureLocks(ldata))
	{
		return imMemErr;
	}
	memSync.Attach(ldata);

	WebMiereScopedLock lock(WebMiereVideoLock(ldata));

	csSDK_int64 theFrame = 0;
	if (ldata->frameRatePrTime > 0)
	{
		theFrame = static_cast<csSDK_int64>(sourceVideoRec->inFrameTime / ldata->frameRatePrTime);
	}

	if (theFrame < 0)
	{
		theFrame = 0;
	}
	if (ldata->numFrames > 0 && theFrame > ldata->numFrames - 1)
	{
		theFrame = ldata->numFrames - 1;
	}
	const bool			ppixAvailable	= (ldata->PPixSuite != NULL);
	const bool			ppix2Available	= (ldata->PPix2Suite != NULL);
	VideoDecoder		*decoder		= EnsureDecoder(ldataH);


	WebMiereOutputFormat	outFmt;
	if (!SelectOutputFormat(sourceVideoRec->inFrameFormats, sourceVideoRec->inNumFrameFormats,
							ppixAvailable, ppix2Available && !ldata->hasAlpha, ldata->width, ldata->height, &outFmt))
	{
		return imOtherErr;
	}


#if WEBMIERE_ENABLE_YUV420P_RETURN
	if (outFmt.kind == WEBMIERE_OUTPUT_YUV420P8)
	{
		prMALError yuvResult = imOtherErr;
		bool attemptedYuv = false;
		if (decoder != NULL && ppix2Available)
		{
			attemptedYuv = true;
			yuvResult = TryGetSourceVideoYUV420P(ldata, sourceVideoRec, outFmt, decoder, theFrame);
			if (yuvResult == malNoError)
			{
				return malNoError;
			}
			if (yuvResult == imFileReadFailed || decoder->HadReadError())
			{
				DisposeOutputPPix(ldata, sourceVideoRec->outFrame);
				return imFileReadFailed;
			}
			if (yuvResult == imDecompressionError || decoder->HadDecodeError())
			{
				DisposeOutputPPix(ldata, sourceVideoRec->outFrame);
				return imDecompressionError;
			}
		}
		if (attemptedYuv)
		{
			DisposeOutputPPix(ldata, sourceVideoRec->outFrame);
		}
		if (!SelectBgraFallbackFormat(sourceVideoRec->inFrameFormats, sourceVideoRec->inNumFrameFormats,
									  ppixAvailable, ldata->width, ldata->height, &outFmt))
		{
			return (yuvResult != malNoError) ? yuvResult : imOtherErr;
		}
	}
#endif


	char		*frameBuffer = NULL;
	csSDK_int32	rowBytes	 = 0;
	result = CreateOutputPPix(ldata, sourceVideoRec->outFrame, outFmt, &frameBuffer, &rowBytes);
	if (result != malNoError)
	{
		return result;
	}

	try
	{
		bool decoded = false;
		if (decoder != NULL && IsBgraPixelFormat(outFmt.prFormat) && frameBuffer != NULL)
		{
			decoded = decoder->DecodeFrameToBGRA(
				theFrame,
				reinterpret_cast<uint8_t*>(frameBuffer),
				rowBytes,
				outFmt.width,
				outFmt.height);
		}

		if (!decoded)
		{
			const bool readFailed = (decoder != NULL && decoder->HadReadError());
			DisposeOutputPPix(ldata, sourceVideoRec->outFrame);
			if (readFailed) return imFileReadFailed;
			return decoder != nullptr && decoder->HadDecodeError() ? imDecompressionError : imOtherErr;
		}
	}
	catch (const std::bad_alloc&)
	{
		DisposeOutputPPix(ldata, sourceVideoRec->outFrame);
		return imMemErr;
	}
	catch (...)
	{
		DisposeOutputPPix(ldata, sourceVideoRec->outFrame);
		return imOtherErr;
	}

	return malNoError;
}


static prMALError
SDKReadAudioSamples(
	ImporterLocalRecH	ldataH,
	imImportAudioRec7	*audioRec7,
	AudioDecoder		*ad,
	PrAudioSample		*savedPosition)
{
	if (ldataH == NULL || *ldataH == NULL || audioRec7 == NULL || savedPosition == NULL)
	{
		return imOtherErr;
	}

	const csSDK_int32	numChannels	= (*ldataH)->audio.channels;
	const int64_t		reqSize		= static_cast<int64_t>(audioRec7->size);
	const PrAudioSample	total		= (*ldataH)->audio.sourceSampleFrames;

	if (numChannels < 0 || numChannels > 2)
	{
		return imOtherErr;
	}
	if (reqSize > static_cast<int64_t>((std::numeric_limits<size_t>::max)() / sizeof(float)))
	{
		return imMemErr;
	}

	if (audioRec7->buffer != NULL && reqSize > 0)
	{
		for (csSDK_int32 ch = 0; ch < numChannels; ch++)
		{
			if (audioRec7->buffer[ch] != NULL)
			{
				std::memset(audioRec7->buffer[ch], 0, static_cast<size_t>(reqSize) * sizeof(float));
			}
		}
	}


	if (reqSize <= 0 || numChannels <= 0 || (*ldataH)->audio.sampleRate <= 0)
	{
		return malNoError;
	}
	if (audioRec7->buffer == NULL)
	{
		return malNoError;
	}


	PrAudioSample startSample;
	if (audioRec7->position < 0)
	{
		startSample = *savedPosition;
	}
	else
	{
		startSample = audioRec7->position;
	}
	if (startSample < 0)
	{
		startSample = 0;
	}


	if (ad == NULL || ad->Channels() != numChannels)
	{
		return imFileReadFailed;
	}

	int64_t decodeSize = reqSize;
	if (total > 0)
	{
		if (startSample >= total)
		{
			decodeSize = 0;
		}
		else if (decodeSize > static_cast<int64_t>(total - startSample))
		{
			decodeSize = static_cast<int64_t>(total - startSample);
		}
	}
	if (decodeSize > 0)
	{
		const int64_t delivered = ad->ReadSamples(static_cast<int64_t>(startSample),
			decodeSize, audioRec7->buffer, numChannels);
		if (ad->HadReadError())
		{
			return imFileReadFailed;
		}
		// Only samples after the published end may be synthesized as silence.
		if ((*ldataH)->audio.aac.length > 0 && delivered != decodeSize)
			return imDecompressionError;
	}


	PrAudioSample next = WebMiereSaturatingAddAudioSamples(startSample, reqSize);
	if (total > 0 && next > total)
	{
		next = total;
	}
	*savedPosition = next;


	return malNoError;
}


static prMALError
SDKImportAudio7(
	imStdParms			*stdParms,
	imFileRef			fileRef,
	imImportAudioRec7	*audioRec7)
{
	(void)fileRef;

	if (!WebMiereHasMemoryFuncs(stdParms) || audioRec7 == NULL)
	{
		return imOtherErr;
	}

	ImporterLocalRecH ldataH = reinterpret_cast<ImporterLocalRecH>(audioRec7->privateData);

	WebMiereHandleLock handleLock(stdParms, ldataH);
	ImporterLocalRecP ldata = handleLock.Get();
	if (ldata == NULL)
	{
		return imOtherErr;
	}
	if (!ldata->hasAudio)
	{
		return imOtherErr;
	}
	if (!WebMiereEnsureLocks(ldata))
	{
		return imMemErr;
	}

	WebMiereScopedLock lock(WebMiereAudioLock(ldata));
	AudioDecoder *ad = EnsureAudioDecoder(ldataH);
	return SDKReadAudioSamples(ldataH, audioRec7, ad, &ldata->savedAudioPosition);
}


static prMALError
SDKResetSequentialAudio(
	imStdParms			*stdParms,
	imFileRef			fileRef,
	imImportAudioRec7	*audioRec7)
{
	(void)fileRef;

	if (!WebMiereHasMemoryFuncs(stdParms) || audioRec7 == NULL)
	{
		return imOtherErr;
	}

	ImporterLocalRecH ldataH = reinterpret_cast<ImporterLocalRecH>(audioRec7->privateData);

	WebMiereHostMemorySyncGuard memSync;
	WebMiereHandleLock handleLock(stdParms, ldataH);
	ImporterLocalRecP ldata = handleLock.Get();
	if (ldata == NULL)
	{
		return imOtherErr;
	}
	if (!ldata->hasAudio)
	{
		return imOtherErr;
	}
	if (!WebMiereEnsureLocks(ldata))
	{
		return imMemErr;
	}
	memSync.Attach(ldata);

	WebMiereScopedLock lock(WebMiereSequentialAudioLock(ldata));
	if (ldata->sequentialAudioDecoder != NULL)
	{
		delete ldata->sequentialAudioDecoder;
		ldata->sequentialAudioDecoder = NULL;
		WebMiereReleaseSequentialAudioHostMemory(ldata);
	}
	ldata->savedSequentialAudioPosition = (audioRec7->position >= 0) ? audioRec7->position : 0;

	return malNoError;
}


static prMALError
SDKGetSequentialAudio(
	imStdParms			*stdParms,
	imFileRef			fileRef,
	imImportAudioRec7	*audioRec7)
{
	(void)fileRef;

	if (!WebMiereHasMemoryFuncs(stdParms) || audioRec7 == NULL)
	{
		return imOtherErr;
	}

	ImporterLocalRecH ldataH = reinterpret_cast<ImporterLocalRecH>(audioRec7->privateData);

	WebMiereHostMemorySyncGuard memSync;
	WebMiereHandleLock handleLock(stdParms, ldataH);
	ImporterLocalRecP ldata = handleLock.Get();
	if (ldata == NULL)
	{
		return imOtherErr;
	}
	if (!ldata->hasAudio)
	{
		return imOtherErr;
	}
	if (!WebMiereEnsureLocks(ldata))
	{
		return imMemErr;
	}
	memSync.Attach(ldata);

	WebMiereScopedLock lock(WebMiereSequentialAudioLock(ldata));
	AudioDecoder *ad = EnsureSequentialAudioDecoder(ldataH);
	return SDKReadAudioSamples(ldataH, audioRec7, ad, &ldata->savedSequentialAudioPosition);
}


static VideoDecoder *
EnsureDecoder(ImporterLocalRecH ldataH)
{
	if (ldataH == NULL || *ldataH == NULL)
	{
		return NULL;
	}
	if (!(*ldataH)->hasVideo)
	{
		return NULL;
	}

	WebMiereScopedLock lock(WebMiereVideoLock(ldataH));

	if ((*ldataH)->decoder == NULL)
	{
		try
		{
			std::unique_ptr<VideoDecoder> dec(new VideoDecoder());
			dec->SetHostMemoryTracker(WebMiereHostMemoryTracker(*ldataH));
			if (!dec->Open((*ldataH)->filePath, (*ldataH)->numFrames))
			{
				return NULL;
			}
			(*ldataH)->decoder = dec.release();
		}
		catch (...)
		{
			return NULL;
		}
	}

	return (*ldataH)->decoder;
}


static AudioDecoder *
EnsureAudioDecoder(ImporterLocalRecH ldataH)
{
	if (ldataH == NULL || *ldataH == NULL)
	{
		return NULL;
	}
	if (!(*ldataH)->hasAudio || (*ldataH)->audio.ffmpegStreamIndex < 0)
	{
		return NULL;
	}

	WebMiereScopedLock lock(WebMiereAudioLock(ldataH));

	if ((*ldataH)->audioDecoder == NULL)
	{
		try
		{
			std::unique_ptr<AudioDecoder> ad(new AudioDecoder());
			if (!ad->Open((*ldataH)->filePath, (*ldataH)->audio.ffmpegStreamIndex,
						  (*ldataH)->audio.aac.length > 0 ? &(*ldataH)->audio.aac : nullptr))
			{
				return NULL;
			}
			(*ldataH)->audioDecoder = ad.release();
		}
		catch (...)
		{
			return NULL;
		}
	}

	return (*ldataH)->audioDecoder;
}


static AudioDecoder *
EnsureSequentialAudioDecoder(ImporterLocalRecH ldataH)
{
	if (ldataH == NULL || *ldataH == NULL)
	{
		return NULL;
	}
	if (!(*ldataH)->hasAudio || (*ldataH)->audio.ffmpegStreamIndex < 0)
	{
		return NULL;
	}

	WebMiereScopedLock lock(WebMiereSequentialAudioLock(*ldataH));

	if ((*ldataH)->sequentialAudioDecoder == NULL)
	{
		try
		{
			std::unique_ptr<AudioDecoder> ad(new AudioDecoder());
			if (!ad->Open((*ldataH)->filePath, (*ldataH)->audio.ffmpegStreamIndex,
						  (*ldataH)->audio.aac.length > 0 ? &(*ldataH)->audio.aac : nullptr))
			{
				return NULL;
			}
			const size_t openBytes = ad->EstimateOpenHostMemoryBytes();
			(*ldataH)->sequentialAudioDecoder = ad.release();
			if (openBytes > 0 && (*ldataH)->locks != NULL)
			{
				auto *account = &reinterpret_cast<WebMiereInstanceLocks*>((*ldataH)->locks)->hostMemory;
				{
					std::lock_guard<std::mutex> memLock(account->mutex);
					account->sequentialAudioHostBytes = openBytes;
				}
				WebMiereAdjustHostMemory(account, static_cast<int64_t>(openBytes));
			}
		}
		catch (...)
		{
			return NULL;
		}
	}

	return (*ldataH)->sequentialAudioDecoder;
}


static bool
IsBgraPixelFormat(PrPixelFormat fmt)
{
	return fmt == PrPixelFormat_BGRA_4444_8u;
}


static void
SetOutputFormat(
	WebMiereOutputFormat	*out,
	PrPixelFormat		prFormat,
	WebMiereOutputKind		kind,
	csSDK_int32			width,
	csSDK_int32			height)
{
	out->prFormat = prFormat;
	out->kind     = kind;
	out->width    = width;
	out->height   = height;
}


static void
ResolveFrameSize(
	const imFrameFormat	*format,
	csSDK_int32			nativeWidth,
	csSDK_int32			nativeHeight,
	csSDK_int32			*outWidth,
	csSDK_int32			*outHeight)
{
	csSDK_int32 w = (format != NULL) ? format->inFrameWidth : 0;
	csSDK_int32 h = (format != NULL) ? format->inFrameHeight : 0;
	if (w == 0)
	{
		w = nativeWidth;
	}
	if (h == 0)
	{
		h = nativeHeight;
	}
	*outWidth  = w;
	*outHeight = h;
}


static bool
IsValidYUV420PSize(csSDK_int32 width, csSDK_int32 height)
{
	return WebMiereIsValidYuv420Size(width, height);
}


static bool
SelectPreferredAnyFormat(
	bool				ppixAvailable,
	bool				ppix2Available,
	csSDK_int32			width,
	csSDK_int32			height,
	WebMiereOutputFormat	*out)
{
#if WEBMIERE_ENABLE_YUV420P_RETURN && WEBMIERE_PREFER_YUV420P_RETURN
	if (ppixAvailable && ppix2Available && IsValidYUV420PSize(width, height))
	{
		SetOutputFormat(out, PrPixelFormat_YUV_420_MPEG4_FRAME_PICTURE_PLANAR_8u_709,
						WEBMIERE_OUTPUT_YUV420P8, width, height);
		return true;
	}
#endif

	if (ppixAvailable && WebMiereIsValidVideoSize(width, height))
	{
		SetOutputFormat(out, PrPixelFormat_BGRA_4444_8u,
						WEBMIERE_OUTPUT_BGRA8, width, height);
		return true;
	}

#if WEBMIERE_ENABLE_YUV420P_RETURN
	if (ppixAvailable && ppix2Available && IsValidYUV420PSize(width, height))
	{
		SetOutputFormat(out, PrPixelFormat_YUV_420_MPEG4_FRAME_PICTURE_PLANAR_8u_709,
						WEBMIERE_OUTPUT_YUV420P8, width, height);
		return true;
	}
#endif

	return false;
}


static bool
SelectBgraFallbackFormat(
	const imFrameFormat	*formats,
	csSDK_int32			numFormats,
	bool				ppixAvailable,
	csSDK_int32			nativeWidth,
	csSDK_int32			nativeHeight,
	WebMiereOutputFormat	*out)
{
	if (!ppixAvailable)
	{
		return false;
	}

	if (formats == NULL || numFormats <= 0)
	{
		SetOutputFormat(out, PrPixelFormat_BGRA_4444_8u,
						WEBMIERE_OUTPUT_BGRA8, nativeWidth, nativeHeight);
		return WebMiereIsValidVideoSize(nativeWidth, nativeHeight);
	}

	for (csSDK_int32 i = 0; i < numFormats; i++)
	{
		const PrPixelFormat fmt = formats[i].inPixelFormat;
		if (fmt == 0 || fmt == PrPixelFormat_BGRA_4444_8u)
		{
			csSDK_int32 w = 0;
			csSDK_int32 h = 0;
			ResolveFrameSize(&formats[i], nativeWidth, nativeHeight, &w, &h);
			if (WebMiereIsValidVideoSize(w, h))
			{
				SetOutputFormat(out, PrPixelFormat_BGRA_4444_8u,
								WEBMIERE_OUTPUT_BGRA8, w, h);
				return true;
			}
		}
	}

	return false;
}


static bool
SelectOutputFormat(
	const imFrameFormat	*formats,
	csSDK_int32			numFormats,
	bool				ppixAvailable,
	bool				ppix2Available,
	csSDK_int32			nativeWidth,
	csSDK_int32			nativeHeight,
	WebMiereOutputFormat	*out)
{

	SetOutputFormat(out, PrPixelFormat_BGRA_4444_8u,
					WEBMIERE_OUTPUT_BGRA8, nativeWidth, nativeHeight);

	if (formats == NULL || numFormats <= 0)
	{
		return SelectPreferredAnyFormat(ppixAvailable, ppix2Available,
										nativeWidth, nativeHeight, out);
	}

	for (csSDK_int32 i = 0; i < numFormats; i++)
	{
		csSDK_int32 w = 0;
		csSDK_int32 h = 0;
		ResolveFrameSize(&formats[i], nativeWidth, nativeHeight, &w, &h);

		if (formats[i].inPixelFormat == 0)
		{
			if (SelectPreferredAnyFormat(ppixAvailable, ppix2Available, w, h, out))
			{
				return true;
			}
			continue;
		}

#if WEBMIERE_ENABLE_YUV420P_RETURN

		if (formats[i].inPixelFormat == PrPixelFormat_YUV_420_MPEG4_FRAME_PICTURE_PLANAR_8u_709 &&
			ppixAvailable && ppix2Available && IsValidYUV420PSize(w, h))
		{
			SetOutputFormat(out, PrPixelFormat_YUV_420_MPEG4_FRAME_PICTURE_PLANAR_8u_709,
							WEBMIERE_OUTPUT_YUV420P8, w, h);
			return true;
		}
#endif

		if (formats[i].inPixelFormat == PrPixelFormat_BGRA_4444_8u &&
			ppixAvailable && WebMiereIsValidVideoSize(w, h))
		{
			SetOutputFormat(out, PrPixelFormat_BGRA_4444_8u,
							WEBMIERE_OUTPUT_BGRA8, w, h);
			return true;
		}
	}

	return false;
}


static prMALError
CreateOutputPPix(
	ImporterLocalRecP		ldata,
	PPixHand				*outFrame,
	const WebMiereOutputFormat	&fmt,
	char					**outBuffer,
	csSDK_int32				*outRowBytes)
{
	if (outBuffer)   *outBuffer   = NULL;
	if (outRowBytes) *outRowBytes = 0;
	if (outFrame)    *outFrame    = NULL;

	if (ldata == NULL || ldata->PPixCreatorSuite == NULL || outFrame == NULL ||
		!WebMiereIsValidVideoSize(fmt.width, fmt.height))
	{
		return imOtherErr;
	}

	prRect theRect;
	prSetRect(&theRect, 0, 0, fmt.width, fmt.height);

	const prSuiteError createErr = ldata->PPixCreatorSuite->CreatePPix(
		outFrame,
		PrPPixBufferAccess_ReadWrite,
		fmt.prFormat,
		&theRect);
	if (createErr != suiteError_NoError || *outFrame == NULL)
	{
		*outFrame = NULL;
		return (createErr != suiteError_NoError)
			? MapSuiteErrorToImporterError(createErr)
			: imOtherErr;
	}


	if (fmt.kind == WEBMIERE_OUTPUT_BGRA8 && outBuffer != NULL && outRowBytes != NULL)
	{
		if (ldata->PPixSuite == NULL)
		{
			DisposeOutputPPix(ldata, outFrame);
			return imOtherErr;
		}

		const prSuiteError gp = ldata->PPixSuite->GetPixels(*outFrame, PrPPixBufferAccess_ReadWrite, outBuffer);
		const prSuiteError gr = ldata->PPixSuite->GetRowBytes(*outFrame, outRowBytes);
		if (gp != suiteError_NoError || gr != suiteError_NoError ||
			*outBuffer == NULL || *outRowBytes == 0)
		{
			*outBuffer   = NULL;
			*outRowBytes = 0;
			DisposeOutputPPix(ldata, outFrame);
			if (gp != suiteError_NoError)
			{
				return MapSuiteErrorToImporterError(gp);
			}
			if (gr != suiteError_NoError)
			{
				return MapSuiteErrorToImporterError(gr);
			}
			return imOtherErr;
		}
	}
	return malNoError;
}


static void
DisposeOutputPPix(ImporterLocalRecP ldata, PPixHand *outFrame)
{
	if (outFrame != NULL && *outFrame != NULL && ldata->PPixSuite != NULL)
	{
		ldata->PPixSuite->Dispose(*outFrame);
		*outFrame = NULL;
	}
}

#if WEBMIERE_ENABLE_YUV420P_RETURN


static prMALError
TryGetSourceVideoYUV420P(
	ImporterLocalRecP		ldata,
	imSourceVideoRec		*sourceVideoRec,
	const WebMiereOutputFormat	&outFmt,
	VideoDecoder			*decoder,
	int64_t					theFrame)
{
	if (ldata->PPix2Suite == NULL)
	{
		return imOtherErr;
	}

	prMALError cr = CreateOutputPPix(ldata, sourceVideoRec->outFrame, outFmt, NULL, NULL);
	if (cr != malNoError)
	{
		return cr;
	}

	try
	{
		char			*yP = NULL, *uP = NULL, *vP = NULL;
		csSDK_uint32	yRB = 0, uRB = 0, vRB = 0;
		prSuiteError pe = ldata->PPix2Suite->GetYUV420PlanarBuffers(
			*sourceVideoRec->outFrame, PrPPixBufferAccess_ReadWrite,
			&yP, &yRB, &uP, &uRB, &vP, &vRB);
		if (pe != suiteError_NoError || yP == NULL || uP == NULL || vP == NULL)
		{
			DisposeOutputPPix(ldata, sourceVideoRec->outFrame);
			return (pe != suiteError_NoError)
				? MapSuiteErrorToImporterError(pe)
				: imOtherErr;
		}

		const int yRBs = static_cast<int>(static_cast<csSDK_int32>(yRB));
		const int uRBs = static_cast<int>(static_cast<csSDK_int32>(uRB));
		const int vRBs = static_cast<int>(static_cast<csSDK_int32>(vRB));
		const int w    = outFmt.width;
		const int h    = outFmt.height;


		bool ok = decoder->DecodeFrameToYUV420P(
			theFrame,
			reinterpret_cast<uint8_t*>(yP), yRBs,
			reinterpret_cast<uint8_t*>(uP), uRBs,
			reinterpret_cast<uint8_t*>(vP), vRBs,
			w, h);
		if (!ok)
		{
			const bool readFailed = decoder->HadReadError();
			const bool decodeFailed = decoder->HadDecodeError();
			DisposeOutputPPix(ldata, sourceVideoRec->outFrame);
			if (readFailed)
			{
				return imFileReadFailed;
			}
			return decodeFailed ? imDecompressionError : imOtherErr;
		}
		return malNoError;
	}
	catch (const std::bad_alloc&)
	{
		DisposeOutputPPix(ldata, sourceVideoRec->outFrame);
		return imMemErr;
	}
	catch (...)
	{
		DisposeOutputPPix(ldata, sourceVideoRec->outFrame);
		return imOtherErr;
	}
}
#endif

#if WEBMIERE_ENABLE_DIAGNOSTICS
// Read-only per-open diagnostics for the SDK benchmark host.
extern "C" __declspec(dllexport) bool WebMiereReadCacheStats(imStdParms* parms, void* privateData,
                                                             CacheStats* out, size_t size)
{
    if (!out || (size != sizeof(CacheStats) && size != kCacheStatsV1Size && size != kCacheStatsV2Size) ||
        !privateData || !WebMiereHasMemoryFuncs(parms)) return false;
    WebMiereHandleLock handle(parms, reinterpret_cast<ImporterLocalRecH>(privateData));
    auto* local = handle.Get();
    if (!local || !local->locks) return false;
    WebMiereScopedLock lock(WebMiereVideoLock(local));
    if (!local->decoder) return false;
    const CacheStats stats = local->decoder->cacheStats();
    std::memcpy(out, &stats, size);
    return true;
}
#endif
