#define _WIN32_WINNT _WIN32_WINNT_WIN8

// This spits out interesting stats periodically to the console
#define BF_GC_PRINTSTATS

// Disable efficient new mass-freeing in TCMalloc
//#define BF_GC_USE_OLD_FREE

#ifdef BF_DEBUG
// Useful for tracing down memory corruption -- memory isn't returned to TCMalloc, it's just marked as freed.  You'll run out eventually
//#define BF_NO_FREE_MEMORY
// Old and not too useful
//#define BG_GC_TRACKPTRS
#endif

#if defined BF_OBJECT_TRACK_ALLOCNUM && defined BF_NO_FREE_MEMORY
//#define BF_GC_VERIFY_SWEEP_IDS
#endif

//#define BF_SECTION_NURSERY

#ifdef BF_PLATFORM_WINDOWS
#include <direct.h>
#endif

#include "gc.h"

bf::System::DbgRawAllocData sEmptyAllocData = { 0 };
bf::System::DbgRawAllocData sObjectAllocData = { 0 };


#ifdef BF_GC_SUPPORTED

#include <fstream>
#include "BeefySysLib/Common.h"
#include "BeefySysLib/BFApp.h"
#include "BeefySysLib/util/CritSect.h"
#include "BeefySysLib/util/BeefPerf.h"
#include "BeefySysLib/util/HashSet.h"
#include "BeefySysLib/util/Dictionary.h"
#include "BeefySysLib/util/Deque.h"
#include <unordered_set>
#include "../rt/BfObjects.h"
#include "../rt/Thread.h"
#include <map>

#define TCMALLOC_NO_MALLOCGUARD
#define TCMALLOC_NAMESPACE tcmalloc_raw
#define TCMALLOC_EXTERN static
#include "gperftools/src/tcmalloc.cc"

using namespace tcmalloc_raw;
using namespace Beefy;

struct DeferredFreeEntry
{
	bf::System::Object* mObject;
	intptr mAllocSize;
};

static Beefy::Deque<DeferredFreeEntry> gDeferredFrees;
static intptr gRawAllocSize = 0;
static intptr gMaxRawAllocSize = 0;
static intptr gDeferredObjectFreeSize = 0;

void BFGC::RawInit()
{
	if (UNLIKELY(Static::pageheap() == NULL)) ThreadCache::InitModule();
	ThreadCache::InitTSD();
	gGCDbgData.mRawRootPtr = Static::pageheap()->pagemap_.root_;
	gGCDbgData.mRawObjectSentinel = &sObjectAllocData;
}

void BFGC::RawMarkSpan(tcmalloc_raw::Span* span, int expectedStartPage)
{
	if ((gBfRtDbgFlags & BfRtFlags_ObjectHasDebugFlags) == 0)
		return;

	if (span->location != tcmalloc_raw::Span::IN_USE)
		return;

	if (span->start != expectedStartPage)
	{
		// This check covers when a new multi-page span is being put into place
		//  and we catch after the first block, and it also catches the case
		//  when the allocator splits a span and the pagemap can hold a reference
		//  to a span that no longer covers that location.  					
		//  For both of these cases we  ignore the span.  Remember, the worst case 
		//  here is that we'll miss a sweep of an object, which would just delay it's 
		//  cleanup until next GC cycle.  Because the GC is the sole freer of spans,
		//  there can never be a case where we find a valid span and then the span
		//  changes sizeclass or location before we can scan the memory it points to.
		//
		// This also covers the case where a page spans over a radix map section and
		//  we catch it on an outer loop again
		return;
	}

	intptr pageSize = (intptr)1 << kPageShift;
	intptr spanSize = pageSize * span->length;
	void* spanStart = (void*)((intptr)span->start << kPageShift);
	void* spanEnd = (void*)((intptr)spanStart + spanSize);
	void* spanPtr = spanStart;

	BF_LOGASSERT((spanStart >= tcmalloc_raw::PageHeap::sAddressStart) && (spanEnd <= tcmalloc_raw::PageHeap::sAddressEnd));

	intptr elementSize = Static::sizemap()->ByteSizeForClass(span->sizeclass);
	if (elementSize == 0)
		elementSize = spanSize;
	BF_LOGASSERT(elementSize >= sizeof(bf::System::Object));

	while (spanPtr <= (uint8*)spanEnd - elementSize)
	{
		bf::System::DbgRawAllocData* rawAllocData = *(bf::System::DbgRawAllocData**)((uint8*)spanPtr + elementSize - sizeof(intptr));
		if (rawAllocData != NULL)
		{	
			if (rawAllocData->mMarkFunc != NULL)
			{					
				intptr extraDataSize = sizeof(intptr);
				if (rawAllocData->mMaxStackTrace == 1)
				{
					extraDataSize += sizeof(intptr) + 2;
					extraDataSize += *(uint16*)((uint8*)spanPtr + elementSize - sizeof(intptr) - sizeof(intptr) - 2);
				}
				else if (rawAllocData->mMaxStackTrace > 1)
				{
					intptr stackTraceCount = *(intptr*)((uint8*)spanPtr + elementSize - sizeof(intptr) - sizeof(intptr));					
					extraDataSize += (1 + stackTraceCount) * sizeof(intptr) + 2;
					extraDataSize += *(uint16*)((uint8*)spanPtr + elementSize - sizeof(intptr) - sizeof(intptr) - stackTraceCount * sizeof(intptr) - 2);					
				}

				struct MarkTarget
				{
				};
				typedef void(MarkTarget::*MarkFunc)();
				MarkFunc markFunc = *(MarkFunc*)&rawAllocData->mMarkFunc;
				
				auto typeData = rawAllocData->mType->GetTypeData();
				if (typeData != NULL)					
				{
					// It's possible we can overestimate elemCount, particularly for large allocations. This doesn't cause a problem
					//  because we can safely mark on complete random memory -- pointer values are always validated before being followed
					intptr elemStride = BF_ALIGN(typeData->mSize, typeData->mAlign);
					if (elemStride > 0)
					{
						intptr dataSize = elementSize - extraDataSize;
						intptr elemCount = dataSize / elemStride;
						for (intptr elemIdx = 0; elemIdx < elemCount; elemIdx++)
						{
							(((MarkTarget*)((uint8*)spanPtr + elemIdx * elemStride))->*markFunc)();
						}
					}
				}
			}
		}

		spanPtr = (void*)((intptr)spanPtr + elementSize);
	}
}

void BFGC::RawMarkAll()
{
	//BP_ZONE("Sweep");

	mCurLiveObjectCount = 0;

#ifdef BF_GC_VERIFY_SWEEP_IDS
	maxAllocNum = bf::System::Object::sCurAllocNum;
	allocIdSet.clear();
#endif

	auto pageHeap = Static::pageheap();
	if (pageHeap == NULL)
		return;

	intptr leafCheckCount = 0;

#ifdef BF32
	for (int rootIdx = 0; rootIdx < PageHeap::PageMap::ROOT_LENGTH; rootIdx++)
	{
		PageHeap::PageMap::Leaf* rootLeaf = Static::pageheap()->pagemap_.root_[rootIdx];
		if (rootLeaf == NULL)
			continue;

		for (int leafIdx = 0; leafIdx < PageHeap::PageMap::LEAF_LENGTH; leafIdx++)
		{
			leafCheckCount++;

			tcmalloc_raw::Span* span = (tcmalloc_raw::Span*)rootLeaf->values[leafIdx];
			if (span != NULL)
			{
				int expectedStartPage = (rootIdx * PageHeap::PageMap::LEAF_LENGTH) + leafIdx;
				RawMarkSpan(span, expectedStartPage);
				// We may be tempted to advance by span->length here, BUT
				// let us just scan all leafs becuause span data is
				// sometimes invalid and a long invalid span can cause
				// us to skip over an actual valid span
			}
		}
	}
#else
	for (int pageIdx1 = 0; pageIdx1 < PageHeap::PageMap::INTERIOR_LENGTH; pageIdx1++)
	{		
		PageHeap::PageMap::Node* node1 = pageHeap->pagemap_.root_->ptrs[pageIdx1];
		if (node1 == NULL)
			continue;
		for (int pageIdx2 = 0; pageIdx2 < PageHeap::PageMap::INTERIOR_LENGTH; pageIdx2++)
		{
			PageHeap::PageMap::Node* node2 = node1->ptrs[pageIdx2];
			if (node2 == NULL)
				continue;
			for (int pageIdx3 = 0; pageIdx3 < PageHeap::PageMap::LEAF_LENGTH; pageIdx3++)
			{
				leafCheckCount++;

				tcmalloc_raw::Span* span = (tcmalloc_raw::Span*)node2->ptrs[pageIdx3];
				if (span != NULL)
				{
					int expectedStartPage = ((pageIdx1 * PageHeap::PageMap::INTERIOR_LENGTH) + pageIdx2) * PageHeap::PageMap::LEAF_LENGTH + pageIdx3;
					RawMarkSpan(span, expectedStartPage);
					// We may be tempted to advance by span->length here, BUT
					// let us just scan all leafs becuause span data is
					// sometimes invalid and a long invalid span can cause
					// us to skip over an actual valid span
				}
			}
		}
	}
#endif
}

void BFGC::RawReportHandleSpan(tcmalloc_raw::Span* span, int expectedStartPage, int& objectCount, intptr& freeSize, Beefy::Dictionary<bf::System::Type*, AllocInfo>* sizeMap)
{
	if (span->location != tcmalloc_raw::Span::IN_USE)
		return;

	if (span->start != expectedStartPage)
	{
		return;
	}

	intptr pageSize = (intptr)1 << kPageShift;
	intptr spanSize = pageSize * span->length;
	void* spanStart = (void*)((intptr)span->start << kPageShift);
	void* spanEnd = (void*)((intptr)spanStart + spanSize);
	void* spanPtr = spanStart;

	BF_LOGASSERT((spanStart >= tcmalloc_raw::PageHeap::sAddressStart) && (spanEnd <= tcmalloc_raw::PageHeap::sAddressEnd));

	intptr elementSize = Static::sizemap()->ByteSizeForClass(span->sizeclass);
	if (elementSize == 0)
		elementSize = spanSize;		

	while (spanPtr <= (uint8*)spanEnd - elementSize)
	{
		bf::System::DbgRawAllocData* rawAllocData = *(bf::System::DbgRawAllocData**)((uint8*)spanPtr + elementSize - sizeof(intptr));
		if (rawAllocData != NULL)
		{
			bf::System::Type* type = rawAllocData->mType;

			AllocInfo* sizePtr = NULL;

			if (sizeMap == NULL)
			{
				intptr extraDataSize = sizeof(intptr);

				RawLeakInfo rawLeakInfo;
				rawLeakInfo.mRawAllocData = rawAllocData;
				rawLeakInfo.mDataPtr = spanPtr;
				
				if (rawAllocData->mMaxStackTrace == 1)
				{
					extraDataSize += sizeof(intptr);
					rawLeakInfo.mStackTraceCount = 1;
					rawLeakInfo.mStackTracePtr = (uint8*)spanPtr + elementSize - sizeof(intptr) - sizeof(intptr);
				}
				else if (rawAllocData->mMaxStackTrace > 1)
				{
					rawLeakInfo.mStackTraceCount = *(intptr*)((uint8*)spanPtr + elementSize - sizeof(intptr) - sizeof(intptr));
					rawLeakInfo.mStackTracePtr = (uint8*)spanPtr + elementSize - sizeof(intptr) - sizeof(intptr) - rawLeakInfo.mStackTraceCount * sizeof(intptr);
					extraDataSize += (1 + rawLeakInfo.mStackTraceCount) * sizeof(intptr);
				}
				else
				{
					rawLeakInfo.mStackTraceCount = 0;
					rawLeakInfo.mStackTracePtr = NULL;					
				}
				
				if (rawAllocData->mType != NULL)
				{
					bf::System::Type_NOFLAGS* typeData = rawAllocData->mType->GetTypeData();					
					if (typeData != NULL)
					{
						intptr typeSize = typeData->mSize;
						if (typeSize > 0)
							rawLeakInfo.mDataCount = (elementSize - extraDataSize) / typeSize;
					}
				}
				else
					rawLeakInfo.mDataCount = 1;

				mSweepInfo.mRawLeaks.Add(rawLeakInfo);
				mSweepInfo.mLeakCount++;
			}
			else
			{
				(*sizeMap).TryAdd(type, NULL, &sizePtr);
				sizePtr->mRawSize += elementSize;
				sizePtr->mRawCount++;
			}
			objectCount++;
		}
		else
		{
			freeSize += elementSize;
		}

		// Do other stuff
		spanPtr = (void*)((intptr)spanPtr + elementSize);
	}
}

void BFGC::RawReportScan(int& objectCount, intptr& freeSize, Beefy::Dictionary<bf::System::Type*, AllocInfo>* sizeMap)
{
	auto pageHeap = Static::pageheap();
	if (pageHeap == NULL)
		return;

#ifdef BF32
	for (int rootIdx = 0; rootIdx < PageHeap::PageMap::ROOT_LENGTH; rootIdx++)
	{
		PageHeap::PageMap::Leaf* rootLeaf = Static::pageheap()->pagemap_.root_[rootIdx];
		if (rootLeaf == NULL)
			continue;

		for (int leafIdx = 0; leafIdx < PageHeap::PageMap::LEAF_LENGTH; leafIdx++)
		{			
			tcmalloc_raw::Span* span = (tcmalloc_raw::Span*)rootLeaf->values[leafIdx];
			if (span != NULL)
			{				
				int expectedStartPage = (rootIdx * PageHeap::PageMap::LEAF_LENGTH) + leafIdx;
				RawReportHandleSpan(span, expectedStartPage, objectCount, freeSize, sizeMap);
				// We may be tempted to advance by span->length here, BUT
				// let us just scan all leafs becuause span data is
				// sometimes invalid and a long invalid span can cause
				// us to skip over an actual valid span
			}
		}
	}
#else	
	for (int pageIdx1 = 0; pageIdx1 < PageHeap::PageMap::INTERIOR_LENGTH; pageIdx1++)
	{
		PageHeap::PageMap::Node* node1 = Static::pageheap()->pagemap_.root_->ptrs[pageIdx1];
		if (node1 == NULL)
			continue;
		for (int pageIdx2 = 0; pageIdx2 < PageHeap::PageMap::INTERIOR_LENGTH; pageIdx2++)
		{
			PageHeap::PageMap::Node* node2 = node1->ptrs[pageIdx2];
			if (node2 == NULL)
				continue;
			for (int pageIdx3 = 0; pageIdx3 < PageHeap::PageMap::LEAF_LENGTH; pageIdx3++)
			{				
				tcmalloc_raw::Span* span = (tcmalloc_raw::Span*)node2->ptrs[pageIdx3];
				if (span != NULL)
				{										
					int expectedStartPage = ((pageIdx1 * PageHeap::PageMap::INTERIOR_LENGTH) + pageIdx2) * PageHeap::PageMap::LEAF_LENGTH + pageIdx3;
					RawReportHandleSpan(span, expectedStartPage, objectCount, freeSize, sizeMap);
					// We may be tempted to advance by span->length here, BUT
					// let us just scan all leafs because span data is
					// sometimes invalid and a long invalid span can cause
					// us to skip over an actual valid span
				}
			}
		}
	}
#endif
}

void BFGC::RawReport(String& msg, intptr& freeSize, std::multimap<AllocInfo, bf::System::Type*>& orderedSizeMap)
{
	BP_ZONE("RawReport");
	
	int objectCount = 0;

#ifdef BF_GC_VERIFY_SWEEP_IDS
	maxAllocNum = bf::System::Object::sCurAllocNum;
	allocIdSet.clear();
#endif

	intptr leafCheckCount = 0;
	bool overflowed = false;

	Beefy::Dictionary<bf::System::Type*, AllocInfo> sizeMap;

	RawReportScan(objectCount, freeSize, &sizeMap);	
	for (auto& pair : sizeMap)
	{		
		orderedSizeMap.insert(std::make_pair(pair.mValue, pair.mKey));
	}
	
	msg += Beefy::StrFormat("  Live Non-Objects                                               %d\n", objectCount);
}

extern Beefy::StringT<0> gDbgErrorString;

void BFGC::RawShutdown()
{	
	BF_ASSERT(!mRunning);

	while (!gDeferredFrees.IsEmpty())
	{
		DeferredFreeEntry entry = gDeferredFrees.PopBack();
		gDeferredObjectFreeSize -= entry.mAllocSize;		
		tc_free(entry.mObject);
	}
	BF_ASSERT(gDeferredObjectFreeSize == 0);

	int objectCount = 0;
	intptr freeSize = 0;	
	mSweepInfo.mLeakCount = 0;
	RawReportScan(objectCount, freeSize, NULL);	

	if (mSweepInfo.mLeakCount > 0)
	{
		Beefy::String errorStr = StrFormat("%d raw memory leak%s detected.\nMouse over an 'i' icon in the Output panel to view the leaked memory or the associated allocation stack trace.",
			mSweepInfo.mLeakCount, (mSweepInfo.mLeakCount != 1) ? "s" : "");
		gDbgErrorString = errorStr;
		gDbgErrorString += "\n";

		int passLeakCount = 0;

		for (auto& rawLeak : mSweepInfo.mRawLeaks)
		{
			if (passLeakCount == 20000) // Only display so many...
				break;

			Beefy::String typeName;
			if (rawLeak.mRawAllocData->mType != NULL)
				typeName = rawLeak.mRawAllocData->mType->GetFullName() + "*";
			else if (rawLeak.mRawAllocData == &sObjectAllocData)
				typeName = "System.Object";			
			else
				typeName = "uint8*";
			errorStr += "\x1";
			String leakStr = StrFormat("(%s)0x%@", typeName.c_str(), rawLeak.mDataPtr);
			if (rawLeak.mDataCount > 1)
				leakStr += StrFormat(",%d", rawLeak.mDataCount);

			errorStr += StrFormat("LEAK\t%s\n", leakStr.c_str());
			errorStr += StrFormat("   %s\n", leakStr.c_str());

			if (rawLeak.mStackTraceCount > 0)
			{
				errorStr += "\x1";
				errorStr += StrFormat("LEAK\t(System.CallStackAddr*)0x%@", rawLeak.mStackTracePtr);
				if (rawLeak.mStackTraceCount == 1)
					errorStr += StrFormat(", nm");
				else
					errorStr += StrFormat(", %d, na", rawLeak.mStackTraceCount);
				errorStr += StrFormat("\n    [AllocStackTrace]\n");
			}

			if (gDbgErrorString.length() < 256)
				gDbgErrorString += StrFormat("   %s\n", leakStr.c_str());

			passLeakCount++;
		}

		BF_ASSERT(mSweepInfo.mLeakCount > 0);

		gBfRtDbgCallbacks.SetErrorString(gDbgErrorString.c_str());
		gBfRtDbgCallbacks.DebugMessageData_SetupError(errorStr.c_str(), 0);
		BF_DEBUG_BREAK();
	}
	else
	{
		BF_ASSERT(gRawAllocSize == 0);
	}
}

 inline void* BF_do_malloc_pages(ThreadCache* heap, size_t& size)
 {
 	void* result;
 	bool report_large;
  	
 	heap->requested_bytes_ += size;
 	Length num_pages = TCMALLOC_NAMESPACE::pages(size);
 	size = num_pages << kPageShift;
 
 	if ((TCMALLOC_NAMESPACE::FLAGS_tcmalloc_sample_parameter > 0) && heap->SampleAllocation(size)) {
 		result = DoSampledAllocation(size);
 
 		SpinLockHolder h(Static::pageheap_lock());
 		report_large = should_report_large(num_pages);
 	}
 	else {
 		SpinLockHolder h(Static::pageheap_lock());
 		Span* span = Static::pageheap()->New(num_pages);
 		result = (UNLIKELY(span == NULL) ? NULL : SpanToMallocResult(span));
 		report_large = should_report_large(num_pages);
 	}
 
 	if (report_large) {
 		ReportLargeAlloc(num_pages, result);
 	}
  	
 	return result;
 }
 
 inline void* BF_do_malloc_small(ThreadCache* heap, size_t& size)
 {
 	if (size == 0)	
 		size = (int)sizeof(void*);	
 	
 	ASSERT(Static::IsInited());
 	ASSERT(heap != NULL);
 	heap->requested_bytes_ += size;
 	size_t cl = Static::sizemap()->SizeClass(size);
 	size = Static::sizemap()->class_to_size(cl);	
 
 	void* result;
 	if ((TCMALLOC_NAMESPACE::FLAGS_tcmalloc_sample_parameter > 0) && heap->SampleAllocation(size)) {
 		result = DoSampledAllocation(size);
 	}
 	else {
 		// The common case, and also the simplest.  This just pops the
 		// size-appropriate freelist, after replenishing it if it's empty.
 		result = CheckedMallocResult(heap->Allocate(size, cl));
 	}	
 
 	return result;
 }

void* BfRawAllocate(intptr size, bf::System::DbgRawAllocData* rawAllocData, void* stackTraceInfo, int stackTraceCount)
{		
	size_t totalSize = size;	
	totalSize += sizeof(intptr) + 4; // int16 protectBytes, <unused bytes>, int16 sizeOffset, <stack trace data>, DbgRawAllocData ptr
	if (rawAllocData->mMaxStackTrace == 1)
		totalSize += sizeof(intptr);
	else if (rawAllocData->mMaxStackTrace > 1)	
		totalSize += (1 + stackTraceCount) * sizeof(intptr);

	void* result;
 	if (ThreadCache::have_tls &&
 		LIKELY(totalSize < ThreadCache::MinSizeForSlowPath()))
 	{
 		result = BF_do_malloc_small(ThreadCache::GetCacheWhichMustBePresent(), totalSize);
 	}
 	else if (totalSize <= kMaxSize)
 	{
 		result = BF_do_malloc_small(ThreadCache::GetCache(), totalSize);
 	}
 	else 
 	{
 		result = BF_do_malloc_pages(ThreadCache::GetCache(), totalSize);
 	}

	*(uint16*)((uint8*)result + size) = 0xBFBF;	
	
	uint16* markOffsetPtr = NULL;
	if (rawAllocData->mMaxStackTrace == 1)
	{
		memcpy((uint8*)result + totalSize - sizeof(intptr) - sizeof(intptr), stackTraceInfo, sizeof(intptr));
		markOffsetPtr = (uint16*)((uint8*)result + totalSize - sizeof(intptr) - sizeof(intptr) - 2);
	}
	else if (rawAllocData->mMaxStackTrace > 1)
	{		
		*(intptr*)((uint8*)result + totalSize - sizeof(intptr) - sizeof(intptr)) = stackTraceCount;		
		memcpy((uint8*)result + totalSize - sizeof(intptr) - sizeof(intptr) - stackTraceCount*sizeof(intptr), stackTraceInfo, stackTraceCount*sizeof(intptr));
		markOffsetPtr = (uint16*)((uint8*)result + totalSize - sizeof(intptr) - sizeof(intptr) - stackTraceCount * sizeof(intptr) - 2);
	}
	else
	{
		markOffsetPtr = (uint16*)((uint8*)result + totalSize - sizeof(intptr) - 2);
	}

	*markOffsetPtr = ((uint8*)markOffsetPtr) - ((uint8*)result + size);
	memcpy((uint8*)result + totalSize - sizeof(intptr), &rawAllocData, sizeof(intptr));
	
	BfpSystem_InterlockedExchangeAdd32((uint32*)&gRawAllocSize, (uint32)totalSize);

	return result;
}

void BfRawFree(void* ptr)
{	
	const PageID p = reinterpret_cast<uintptr_t>(ptr) >> kPageShift;	
	size_t cl = Static::pageheap()->GetSizeClassIfCached(p);
	intptr allocSize = 0;
	if (cl == 0)
	{
		auto span = Static::pageheap()->GetDescriptor(p);
		if (span != NULL)
		{
			cl = span->sizeclass;
			if (cl == 0)
			{
				allocSize = span->length << kPageShift;
			}
		}
	}
	if (cl != 0)
		allocSize = Static::sizemap()->class_to_size(cl);

	if (allocSize == 0)
	{
		Beefy::String err = Beefy::StrFormat("Memory deallocation requested at invalid address 0x%@", ptr);
		BF_FATAL(err);		
	}

	if (allocSize != 0)
	{	
		BfpSystem_InterlockedExchangeAdd32((uint32*)&gRawAllocSize, (uint32)-allocSize);

		// Clear out the dbg alloc data at the end		
		void** dbgAllocDataAddr = (void**)((uint8*)ptr + allocSize - sizeof(void*));
		if (*dbgAllocDataAddr == 0)
		{
			Beefy::String err = Beefy::StrFormat("Memory deallocation requested at 0x%@ but no allocation is recorded. Double delete?", ptr);
			BF_FATAL(err);
			return;
		}
		
		auto rawAllocData = (bf::System::DbgRawAllocData*)*dbgAllocDataAddr;		
		uint16* markOffsetPtr;
		if (rawAllocData->mMaxStackTrace == 1)
		{
			markOffsetPtr = (uint16*)((uint8*)ptr + allocSize - sizeof(intptr) - sizeof(intptr) - 2);
		}
		else if (rawAllocData->mMaxStackTrace > 1)
		{
			int stackTraceCount = *(int*)((uint8*)ptr + allocSize - sizeof(intptr) - sizeof(intptr));
			markOffsetPtr = (uint16*)((uint8*)ptr + allocSize - sizeof(intptr) - sizeof(intptr) - stackTraceCount * sizeof(intptr) - 2);
		}
		else
		{
			markOffsetPtr = (uint16*)((uint8*)ptr + allocSize - sizeof(intptr) - 2);
		}
		
		int markOffset = *markOffsetPtr;
		if ((markOffset < 2) || (markOffset >= allocSize) || (markOffset > kPageSize + 2) ||
			(*(uint16*)((uint8*)markOffsetPtr - markOffset) != 0xBFBF))
		{
			int requestedSize = (uint8*)markOffsetPtr - (uint8*)ptr - markOffset;
			Beefy::String err = Beefy::StrFormat("Memory deallocation detected write-past-end error in %d-byte raw allocation at 0x%@", requestedSize, ptr);
			BF_FATAL(err);
			return;
		}
		
		if ((*dbgAllocDataAddr == &sObjectAllocData) && ((gBFGC.mMaxRawDeferredObjectFreePercentage != 0) || (!gDeferredFrees.IsEmpty())))
		{
			*dbgAllocDataAddr = NULL;

			AutoCrit autoCrit(gBFGC.mCritSect);
			gMaxRawAllocSize = BF_MAX(gMaxRawAllocSize, gRawAllocSize);
			gDeferredObjectFreeSize += allocSize;
			
			DeferredFreeEntry entry;
			entry.mObject = (bf::System::Object*)ptr;
			entry.mAllocSize = allocSize;
			gDeferredFrees.Add(entry);

			intptr maxDeferredSize = gMaxRawAllocSize * gBFGC.mMaxRawDeferredObjectFreePercentage / 100;
			while (gDeferredObjectFreeSize > maxDeferredSize)
			{
				DeferredFreeEntry entry = gDeferredFrees.PopBack();
				gDeferredObjectFreeSize -= entry.mAllocSize;
				memset(entry.mObject, 0xDD, allocSize - sizeof(void*));
				tc_free(entry.mObject);
			}

			return;
		}

		*dbgAllocDataAddr = NULL;
		BF_FULL_MEMORY_FENCE();
		memset(ptr, 0xDD, allocSize - sizeof(void*));
	}

	tc_free(ptr);
}

#else // BF_GC_SUPPORTED

#include "BeefySysLib/util/HashSet.h"
#include "../rt/Thread.h"

USING_NS_BF;

bool IsDebuggerPresent();
extern Beefy::StringT<0> gDbgErrorString;

struct BfRawAllocInfo
{
	bf::System::DbgRawAllocData* mRawAllocData;
	intptr mSize;
	int32 mStackTraceCount;
	int32 mMarkEpoch;
	int64 mAllocIdx;
};

// Epoch of leaks reported at a test boundary: they are never marked or reported again
#define BF_GC_EPOCH_REPORTED -1

// Never deleted: blocks are still freed while static destructors run at exit
static Dictionary<void*, BfRawAllocInfo>* gRawAllocs = new Dictionary<void*, BfRawAllocInfo>();
static CritSect* gRawAllocCritSect = new CritSect();
static int64 gRawAllocIdx = 0;

#ifdef BF_PLATFORM_LINUX
static void BfGCRegisterCurrentThread();
#endif

void* BfRawAllocate(intptr size, bf::System::DbgRawAllocData* rawAllocData, void* stackTraceInfo, int stackTraceCount)
{
	if ((BFRTFLAGS & BfRtFlags_LeakCheck) == 0)
		return malloc(size);

	void* result = malloc(size + stackTraceCount * sizeof(intptr));
	if (stackTraceCount > 0)
		memcpy((uint8*)result + size, stackTraceInfo, stackTraceCount * sizeof(intptr));
	if (rawAllocData == &sObjectAllocData)
		memset(result, 0, size);

#ifdef BF_PLATFORM_LINUX
	BfGCRegisterCurrentThread();
#endif
	AutoCrit autoCrit(*gRawAllocCritSect);
	BfRawAllocInfo allocInfo = { rawAllocData, size, stackTraceCount, 0, gRawAllocIdx++ };
	gRawAllocs->ForceAdd(result, allocInfo);
	return result;
}

void BfRawFree(void* ptr)
{
	if ((BFRTFLAGS & BfRtFlags_LeakCheck) != 0)
	{
		AutoCrit autoCrit(*gRawAllocCritSect);
		gRawAllocs->Remove(ptr);
	}
	free(ptr);
}

struct BfRawLeak
{
	void* mPtr;
	BfRawAllocInfo mAllocInfo;
};

static int GetObjectAllocStackTrace(bf::System::Object* obj, intptr*& outTrace)
{
#ifdef BFRT_NODBGFLAGS
	return 0;
#else
	if ((obj->mObjectFlags & BfObjectFlag_AllocInfo) != 0)
	{
		intptr size = obj->mDbgAllocInfo;
		outTrace = (intptr*)((uint8*)obj + size + sizeof(intptr));
		return (int)((*(intptr*)((uint8*)obj + size) >> 8) & 0xFFFF);
	}
	if ((obj->mObjectFlags & BfObjectFlag_AllocInfo_Short) != 0)
	{
		outTrace = (intptr*)((uint8*)obj + (obj->mDbgAllocInfo >> 16));
		return (int)(obj->mDbgAllocInfo & 0xFF);
	}
	outTrace = &obj->mDbgAllocInfo;
	return (obj->mDbgAllocInfo > 1) ? 1 : 0;
#endif
}

static void AppendStackTrace(String& str, intptr* trace, int count)
{
	for (int traceIdx = 0; traceIdx < count; traceIdx++)
		str += StrFormat("      0x%llx\n", (unsigned long long)trace[traceIdx]);
}

static void ReportLeaks(Array<BfRawLeak>& objectLeaks, Array<BfRawLeak>& rawLeaks, Dictionary<void*, BfRawAllocInfo>& liveAllocs, bool fromCollector, String* outReport = NULL)
{
	auto compareLeaks = [](const BfRawLeak& lhs, const BfRawLeak& rhs) { return lhs.mAllocInfo.mAllocIdx < rhs.mAllocInfo.mAllocIdx; };
	objectLeaks.Sort(compareLeaks);
	rawLeaks.Sort(compareLeaks);

	HashSet<void*> referenced;
	Array<void*> pending;
	for (auto& leak : objectLeaks)
		pending.Add(leak.mPtr);
	while (!pending.IsEmpty())
	{
		void* ptr = pending.back();
		pending.pop_back();
		BfRawAllocInfo* allocInfo = NULL;
		liveAllocs.TryGetValue(ptr, &allocInfo);
		for (intptr offset = 0; offset + (intptr)sizeof(void*) <= allocInfo->mSize; offset += sizeof(void*))
		{
			void* checkPtr = *(void**)((uint8*)ptr + offset);
			if ((liveAllocs.ContainsKey(checkPtr)) && (referenced.Add(checkPtr)))
				pending.Add(checkPtr);
		}
	}

	bool debuggerPresent = IsDebuggerPresent();
	String report;

	if (!objectLeaks.IsEmpty())
	{
		String errorStr = StrFormat("%d object memory leak%s detected.\nMouse over an 'i' icon in the Output panel to view a leaked object and its allocation stack trace.",
			objectLeaks.mSize, (objectLeaks.mSize != 1) ? "s" : "");
		gDbgErrorString = errorStr;
		gDbgErrorString += "\n";
		report += StrFormat("%d object memory leak%s detected.\n", objectLeaks.mSize, (objectLeaks.mSize != 1) ? "s" : "");

		for (int pass = 0; pass < 2; pass++)
		{
			int passLeakCount = 0;
			for (auto& leak : objectLeaks)
			{
				if (referenced.Contains(leak.mPtr) != (pass == 1))
					continue;

				bf::System::Object* obj = (bf::System::Object*)leak.mPtr;
				String typeName = obj->GetTypeName();

				if (passLeakCount == 0)
				{
					String header = (pass == 0) ? " Unreferenced:\n" : " Referenced by other leaked objects:\n";
					errorStr += "\x1";
					errorStr += "TEXT\t";
					errorStr += header;
					gDbgErrorString += header;
					report += header;
				}

				if (passLeakCount < 20000)
				{
					errorStr += "\x1";
					errorStr += StrFormat("LEAK\t(System.Object)0x%@\n", obj);
					errorStr += StrFormat("   (%s)0x%@\n", typeName.c_str(), obj);
				}
				if (gDbgErrorString.length() < 256)
					gDbgErrorString += StrFormat("   (%s)0x%@\n", typeName.c_str(), obj);

				report += StrFormat("   (%s)0x%llx\n", typeName.c_str(), (unsigned long long)obj);
				intptr* trace = NULL;
				int traceCount = GetObjectAllocStackTrace(obj, trace);
				AppendStackTrace(report, trace, traceCount);
				passLeakCount++;
			}
		}

		if (debuggerPresent)
		{
			BFRTCALLBACKS.SetErrorString(gDbgErrorString.c_str());
			BFRTCALLBACKS.DebugMessageData_SetupError(errorStr.c_str(), 1);
			BF_DEBUG_BREAK();
		}
	}

	if (!rawLeaks.IsEmpty())
	{
		String errorStr = StrFormat("%d raw memory leak%s detected.\nMouse over an 'i' icon in the Output panel to view the leaked memory or the associated allocation stack trace.",
			rawLeaks.mSize, (rawLeaks.mSize != 1) ? "s" : "");
		gDbgErrorString = errorStr;
		gDbgErrorString += "\n";
		report += StrFormat("%d raw memory leak%s detected.\n", rawLeaks.mSize, (rawLeaks.mSize != 1) ? "s" : "");

		int passLeakCount = 0;
		for (auto& leak : rawLeaks)
		{
			auto rawAllocData = leak.mAllocInfo.mRawAllocData;
			String typeName;
			intptr dataCount = 1;
			if (rawAllocData->mType != NULL)
			{
				typeName = rawAllocData->mType->GetFullName() + "*";
				intptr objectSize = ((BFRTFLAGS & BfRtFlags_ObjectHasDebugFlags) != 0) ? sizeof(intptr) * 2 : sizeof(intptr);
				int32 typeSize = *(int32*)((uint8*)rawAllocData->mType + objectSize);
				if (typeSize > 0)
					dataCount = leak.mAllocInfo.mSize / typeSize;
			}
			else
				typeName = "uint8*";

			String leakStr = StrFormat("(%s)0x%@", typeName.c_str(), leak.mPtr);
			if (dataCount > 1)
				leakStr += StrFormat(",%d", dataCount);

			intptr* trace = (intptr*)((uint8*)leak.mPtr + leak.mAllocInfo.mSize);
			int traceCount = leak.mAllocInfo.mStackTraceCount;
			if (passLeakCount < 20000)
			{
				errorStr += "\x1";
				errorStr += StrFormat("LEAK\t%s\n", leakStr.c_str());
				errorStr += StrFormat("   %s\n", leakStr.c_str());
				if (traceCount > 0)
				{
					errorStr += "\x1";
					errorStr += StrFormat("LEAK\t(System.CallStackAddr*)0x%@", trace);
					if (traceCount == 1)
						errorStr += StrFormat(", nm");
					else
						errorStr += StrFormat(", %d, na", traceCount);
					errorStr += StrFormat("\n    [AllocStackTrace]\n");
				}
			}
			if (gDbgErrorString.length() < 256)
				gDbgErrorString += StrFormat("   %s\n", leakStr.c_str());

			report += StrFormat("   (%s)0x%llx", typeName.c_str(), (unsigned long long)leak.mPtr);
			if (dataCount > 1)
				report += StrFormat(",%d", dataCount);
			report += "\n";
			AppendStackTrace(report, trace, traceCount);
			passLeakCount++;
		}

		if (debuggerPresent)
		{
			BFRTCALLBACKS.SetErrorString(gDbgErrorString.c_str());
			BFRTCALLBACKS.DebugMessageData_SetupError(errorStr.c_str(), 0);
			BF_DEBUG_BREAK();
		}
	}

	if ((!debuggerPresent) || (outReport != NULL))
	{
		report += "Allocation stack traces: resolve with addr2line -f -C -e <binary> <address>\n";
		if (outReport != NULL)
		{
			*outReport = report;
			return;
		}
		fputs(report.c_str(), stderr);
		fflush(stderr);
		if (fromCollector)
		{
			// Other threads keep running, so exit without running exit handlers under them
			fflush(stdout);
			_exit(1);
		}
		exit(1);
	}
}

static void SnapshotAllocs(Dictionary<void*, BfRawAllocInfo>& liveAllocs)
{
	AutoCrit autoCrit(*gRawAllocCritSect);
	for (auto& kv : *gRawAllocs)
		liveAllocs[kv.mKey] = kv.mValue;
}

void BfRawShutdown()
{
	if ((BFRTFLAGS & BfRtFlags_LeakCheck) == 0)
		return;

	Dictionary<void*, BfRawAllocInfo> liveAllocs;
	SnapshotAllocs(liveAllocs);

	Array<BfRawLeak> objectLeaks;
	Array<BfRawLeak> rawLeaks;
	for (auto& kv : liveAllocs)
	{
		BfRawLeak leak = { kv.mKey, kv.mValue };
		if (kv.mValue.mRawAllocData == &sObjectAllocData)
		{
			if (((((bf::System::Object*)kv.mKey)->mObjectFlags & BfObjectFlag_Deleted) == 0) && (kv.mValue.mMarkEpoch != BF_GC_EPOCH_REPORTED))
				objectLeaks.Add(leak);
		}
		else
			rawLeaks.Add(leak);
	}
	if ((objectLeaks.IsEmpty()) && (rawLeaks.IsEmpty()))
		return;
	ReportLeaks(objectLeaks, rawLeaks, liveAllocs, false);
}

#ifdef BF_PLATFORM_LINUX

struct BfGCTLSMember
{
	intptr mOffset;
	void* mMarkFunc;
};

struct BfGCThread
{
	BfpThread* mThread;
	intptr mStackStart;
	uint8* mTLSAnchor;
	CritSect mCritSect;
	Array<bf::System::Object*> mStackMarkableObjects;
	bool mSuspended;
};

static __thread uint8 gTLSAnchor;
static __thread BfGCThread* gCurGCThread;
static __thread bool gIsCollectorThread;

static CritSect* gGCThreadsCritSect = new CritSect();
static Array<BfGCThread*>* gGCThreads = new Array<BfGCThread*>();
static Array<BfGCTLSMember>* gGCTLSMembers = new Array<BfGCTLSMember>();
static Array<bf::System::Object*>* gGCPendingThreads = new Array<bf::System::Object*>();
static Array<void*>* gGCMarkStack = new Array<void*>();
static SyncEvent* gGCCollectEvent = new SyncEvent();
static SyncEvent* gGCCollectDoneEvent = new SyncEvent(true);
static BfpTLS* gGCThreadExitTLS = NULL;
static BfpThread* gGCThread = NULL;
static volatile bool gGCExiting = false;
static volatile bool gGCCollectRequested = false;
static BfGCThread* volatile gGCBoundaryThread = NULL;
static volatile intptr gGCBoundaryStack = 0;
static String* gGCBoundaryReport = new String();
static int gGCBoundaryLeakCount = 0;
static SyncEvent* gGCBoundaryDoneEvent = new SyncEvent();
static volatile intptr gGCAutoCollectPeriod = 2000;
static volatile intptr gGCFreeTrigger = 64 * 1024 * 1024;
static intptr gGCDeletedSinceCollect = 0;
static int32 gGCMarkEpoch = 0;
static bool gGCMarkingDeleted = false;

static void BfGCThreadExit(void* threadData)
{
	BfGCThread* gcThread = (BfGCThread*)threadData;
	AutoCrit autoCrit(*gGCThreadsCritSect);
	gGCThreads->Remove(gcThread);
	gCurGCThread = NULL;
	delete gcThread;
}

static void BfGCRegisterCurrentThread()
{
	if ((gCurGCThread != NULL) || (gGCThreadExitTLS == NULL) || (gIsCollectorThread))
		return;

	BfGCThread* gcThread = new BfGCThread();
	gcThread->mThread = BfpThread_GetCurrent();
	intptr stackBase = 0;
	int stackLimit = 0;
	BfpThreadInfo_GetStackInfo(NULL, &stackBase, &stackLimit, BfpThreadInfoFlags_None, NULL);
	gcThread->mStackStart = stackBase;
	gcThread->mTLSAnchor = &gTLSAnchor;
	gcThread->mSuspended = false;
	gCurGCThread = gcThread;
	BfpTLS_SetValue(gGCThreadExitTLS, gcThread);

	AutoCrit autoCrit(*gGCThreadsCritSect);
	gGCThreads->Add(gcThread);
}

static void BfGCMarkPtr(void* ptr)
{
	BfRawAllocInfo* allocInfo = NULL;
	if (!gRawAllocs->TryGetValue(ptr, &allocInfo))
		return;
	if ((allocInfo->mRawAllocData != &sObjectAllocData) || (allocInfo->mMarkEpoch == gGCMarkEpoch) || (allocInfo->mMarkEpoch == BF_GC_EPOCH_REPORTED))
		return;
	bf::System::Object* obj = (bf::System::Object*)ptr;
	if ((obj->mObjectFlags & BfObjectFlag_Allocated) == 0)
		return;
	if ((gGCMarkingDeleted) && ((obj->mObjectFlags & BfObjectFlag_Deleted) == 0))
		return;
	allocInfo->mMarkEpoch = gGCMarkEpoch;
	gGCMarkStack->Add(ptr);
}

static void BfGCMarkMembers(bf::System::Object* obj)
{
	if ((obj->mObjectFlags & BfObjectFlag_Deleted) != 0)
	{
		bool prevMarkingDeleted = gGCMarkingDeleted;
		gGCMarkingDeleted = true;
		BFRTCALLBACKS.Object_GCMarkMembers(obj);
		gGCMarkingDeleted = prevMarkingDeleted;
	}
	else
		BFRTCALLBACKS.Object_GCMarkMembers(obj);
}

static void BfGCDrainMarkStack()
{
	while (!gGCMarkStack->IsEmpty())
	{
		void* ptr = gGCMarkStack->back();
		gGCMarkStack->pop_back();
		BfGCMarkMembers((bf::System::Object*)ptr);
	}
}

static void BfGCScanRange(void* startAddr, intptr length)
{
	void** ptr = (void**)((intptr)startAddr & ~(intptr)(sizeof(intptr) - 1));
	void** endPtr = (void**)((uint8*)startAddr + length);
	for (; ptr < endPtr; ptr++)
		BfGCMarkPtr(*ptr);
}

static void BfGCMarkRawRoots()
{
	typedef void(*MarkFunc)(void*);
	intptr objectSize = ((BFRTFLAGS & BfRtFlags_ObjectHasDebugFlags) != 0) ? sizeof(intptr) * 2 : sizeof(intptr);
	for (auto& kv : *gRawAllocs)
	{
		auto rawAllocData = kv.mValue.mRawAllocData;
		if ((rawAllocData == &sObjectAllocData) || (rawAllocData->mMarkFunc == NULL) || (rawAllocData->mType == NULL))
			continue;
		auto typeData = (bf::System::Type_NOFLAGS*)((uint8*)rawAllocData->mType + objectSize);
		intptr elemStride = BF_ALIGN(typeData->mSize, BF_MAX((int)typeData->mAlign, 1));
		if (elemStride <= 0)
			continue;
		MarkFunc markFunc = (MarkFunc)rawAllocData->mMarkFunc;
		intptr elemCount = kv.mValue.mSize / elemStride;
		for (intptr elemIdx = 0; elemIdx < elemCount; elemIdx++)
			markFunc((uint8*)kv.mKey + elemIdx * elemStride);
	}
}

static bool BfGCMark(BfGCThread* boundaryThread, intptr boundaryStack)
{
	gGCMarkEpoch++;
	if (gGCMarkEpoch <= 0)
		gGCMarkEpoch = 1;

	for (auto gcThread : *gGCThreads)
		gcThread->mCritSect.Lock();

	bool succeeded = true;
	for (auto gcThread : *gGCThreads)
	{
		BfpThreadResult result = BfpThreadResult_UnknownError;
		BfpThread_Suspend(gcThread->mThread, &result);
		gcThread->mSuspended = result == BfpThreadResult_Ok;
		if (!gcThread->mSuspended)
			succeeded = false;
	}

	if (succeeded)
	{
		BFRTCALLBACKS.GC_MarkAllStaticMembers();
		BfGCDrainMarkStack();

		for (auto threadObj : *gGCPendingThreads)
			BfGCMarkPtr(threadObj);
		BfGCDrainMarkStack();

		for (auto gcThread : *gGCThreads)
		{
			for (auto obj : gcThread->mStackMarkableObjects)
				BfGCMarkMembers(obj);

			for (auto& tlsMember : *gGCTLSMembers)
			{
				typedef void(*MarkFunc)(void*);
				((MarkFunc)tlsMember.mMarkFunc)(gcThread->mTLSAnchor + tlsMember.mOffset);
			}

			if (gcThread == boundaryThread)
			{
				// Frames below boundaryStack and this thread's registers belong to calls that returned
				if (gcThread->mStackStart > boundaryStack)
					BfGCScanRange((void*)boundaryStack, gcThread->mStackStart - boundaryStack);
				BfGCDrainMarkStack();
				continue;
			}

			intptr regVals[128];
			int regValCount = 128;
			intptr stackPtr = 0;
			BfpThreadResult result = BfpThreadResult_UnknownError;
			BfpThread_GetIntRegisters(gcThread->mThread, &stackPtr, regVals, &regValCount, &result);
			if (result != BfpThreadResult_Ok)
			{
				succeeded = false;
				break;
			}
			BfGCScanRange(regVals, regValCount * sizeof(intptr));
			if ((stackPtr != 0) && (gcThread->mStackStart > stackPtr))
				BfGCScanRange((void*)stackPtr, gcThread->mStackStart - stackPtr);
			BfGCDrainMarkStack();
		}

		BfGCMarkRawRoots();
		BfGCDrainMarkStack();

		for (auto& kv : *gRawAllocs)
		{
			if ((kv.mValue.mRawAllocData == &sObjectAllocData) && ((((bf::System::Object*)kv.mKey)->mObjectFlags & BfObjectFlag_Allocated) == 0))
				kv.mValue.mMarkEpoch = gGCMarkEpoch;
		}
	}

	for (auto gcThread : *gGCThreads)
	{
		if (gcThread->mSuspended)
			BfpThread_Resume(gcThread->mThread, NULL);
		gcThread->mSuspended = false;
	}
	for (auto gcThread : *gGCThreads)
		gcThread->mCritSect.Unlock();
	return succeeded;
}

static int BfGCCollectNow(BfGCThread* boundaryThread, intptr boundaryStack, String* outReport)
{
	if (!BFRTCALLBACKS.GC_CallRootCallbacks())
		return 0;

	Array<BfRawLeak> objectLeaks;
	Array<void*> deletedFrees;
	{
		AutoCrit allocCrit(*gRawAllocCritSect);
		// Reserved up front: no malloc while threads are stopped, one of them may hold the allocator's lock
		gGCMarkStack->Reserve(gRawAllocs->GetCount() + 64);
		objectLeaks.Reserve(16);
		deletedFrees.Reserve(16);
		gGCDeletedSinceCollect = 0;

		bool marked;
		{
			AutoCrit threadsCrit(*gGCThreadsCritSect);
			marked = BfGCMark(boundaryThread, boundaryStack);
		}
		if (!marked)
			return 0;

		for (auto& kv : *gRawAllocs)
		{
			if ((kv.mValue.mRawAllocData != &sObjectAllocData) || (kv.mValue.mMarkEpoch == gGCMarkEpoch))
				continue;
			bf::System::Object* obj = (bf::System::Object*)kv.mKey;
			if ((obj->mObjectFlags & BfObjectFlag_Deleted) != 0)
				deletedFrees.Add(kv.mKey);
			else if (((obj->mObjectFlags & BfObjectFlag_Allocated) != 0) && (kv.mValue.mMarkEpoch != BF_GC_EPOCH_REPORTED))
			{
				kv.mValue.mMarkEpoch = (outReport != NULL) ? BF_GC_EPOCH_REPORTED : gGCMarkEpoch;
				BfRawLeak leak = { kv.mKey, kv.mValue };
				objectLeaks.Add(leak);
			}
		}
		for (auto ptr : deletedFrees)
		{
			gRawAllocs->Remove(ptr);
			free(ptr);
		}
	}

	if (!objectLeaks.IsEmpty())
	{
		Array<BfRawLeak> rawLeaks;
		Dictionary<void*, BfRawAllocInfo> liveAllocs;
		SnapshotAllocs(liveAllocs);
		ReportLeaks(objectLeaks, rawLeaks, liveAllocs, true, outReport);
	}
	return (int)objectLeaks.mSize;
}

static void BF_CALLTYPE BfGCRun(void* param)
{
	gIsCollectorThread = true;
	BfpThread_SetName(BfpThread_GetCurrent(), "BFGC", NULL);
	while (!gGCExiting)
	{
		intptr period = gGCAutoCollectPeriod;
		gGCCollectEvent->WaitFor((period < 0) ? -1 : (int)BF_MIN(period, 100));
		if (gGCExiting)
			break;

		static uint32 lastCollectTick = BFTickCount();
		BfGCThread* boundaryThread = gGCBoundaryThread;
		if (boundaryThread != NULL)
		{
			gGCBoundaryLeakCount = BfGCCollectNow(boundaryThread, gGCBoundaryStack, gGCBoundaryReport);
			gGCBoundaryThread = NULL;
			lastCollectTick = BFTickCount();
			gGCBoundaryDoneEvent->Set();
			continue;
		}

		uint32 tickNow = BFTickCount();
		period = gGCAutoCollectPeriod;
		if ((period >= 0) && ((intptr)(tickNow - lastCollectTick) >= period))
			gGCCollectRequested = true;
		if (!gGCCollectRequested)
			continue;
		gGCCollectRequested = false;
		lastCollectTick = tickNow;

		BfGCCollectNow(NULL, 0, NULL);
		gGCCollectDoneEvent->Set(true);
	}
}

void BfGCInit()
{
#if !defined(__x86_64__)
	return;
#endif
	if (((BFRTFLAGS & BfRtFlags_LeakCheck) == 0) || (gGCThreadExitTLS != NULL))
		return;
	gGCThreadExitTLS = BfpTLS_Create(BfGCThreadExit);
	BfGCRegisterCurrentThread();
	gGCThread = BfpThread_Create(BfGCRun, NULL, 256 * 1024, BfpThreadCreateFlag_StackSizeReserve, NULL);
}

void BfGCStopCollecting()
{
	if (gGCThread == NULL)
		return;
	gGCExiting = true;
	gGCCollectEvent->Set();
	BfpThread_WaitFor(gGCThread, -1);
	BfpThread_Release(gGCThread);
	gGCThread = NULL;
}

void BfGCCollect(bool async)
{
	if (gGCThread == NULL)
		return;
	gGCCollectDoneEvent->Reset();
	gGCCollectRequested = true;
	gGCCollectEvent->Set();
	if (!async)
		gGCCollectDoneEvent->WaitFor();
}

int32 BfGCCollectTestLeaks(void* stackStart, const char** outReport)
{
	if ((gGCThread == NULL) || (gCurGCThread == NULL))
		return 0;
	gGCBoundaryStack = (intptr)stackStart;
	gGCBoundaryReport->Clear();
	gGCBoundaryThread = gCurGCThread;
	gGCCollectEvent->Set();
	gGCBoundaryDoneEvent->WaitFor();
	*outReport = gGCBoundaryReport->c_str();
	return gGCBoundaryLeakCount;
}

void BfGCSetAutoCollectPeriod(intptr periodMS)
{
	gGCAutoCollectPeriod = periodMS;
}

void BfGCSetCollectFreeThreshold(intptr freeBytes)
{
	gGCFreeTrigger = freeBytes;
}

void BfGCReportTLSMember(void* ptr, void* markFunc)
{
	BfGCTLSMember tlsMember = { (intptr)((uint8*)ptr - &gTLSAnchor), markFunc };
	AutoCrit autoCrit(*gGCThreadsCritSect);
	gGCTLSMembers->Add(tlsMember);
}

void BfGCAddStackMarkableObject(bf::System::Object* obj)
{
	BfGCRegisterCurrentThread();
	if (gCurGCThread == NULL)
		return;
	AutoCrit autoCrit(gCurGCThread->mCritSect);
	gCurGCThread->mStackMarkableObjects.Add(obj);
}

void BfGCRemoveStackMarkableObject(bf::System::Object* obj)
{
	if (gCurGCThread == NULL)
		return;
	AutoCrit autoCrit(gCurGCThread->mCritSect);
	int stackIdx = (int)gCurGCThread->mStackMarkableObjects.LastIndexOf(obj);
	if (stackIdx != -1)
		gCurGCThread->mStackMarkableObjects.RemoveAtFast(stackIdx);
}

void BfGCAddPendingThread(void* internalThread)
{
	bf::System::Object* threadObj = (bf::System::Object*)((BfInternalThread*)internalThread)->mThread;
	if ((threadObj == NULL) || (gGCThreadExitTLS == NULL))
		return;
	AutoCrit autoCrit(*gGCThreadsCritSect);
	if (!gGCPendingThreads->Contains(threadObj))
		gGCPendingThreads->Add(threadObj);
}

extern "C" void BfGCAttachThread()
{
	BfGCRegisterCurrentThread();
}

void BfGCThreadStarted(BfInternalThread* internalThread)
{
	if (gGCThreadExitTLS == NULL)
		return;
	BfGCRegisterCurrentThread();
	AutoCrit autoCrit(*gGCThreadsCritSect);
	gGCPendingThreads->Remove((bf::System::Object*)internalThread->mThread);
}

void BfGCMarkObject(bf::System::Object* obj)
{
	if (obj != NULL)
		BfGCMarkPtr(obj);
}

void BfGCMarkRange(void* ptr, intptr size)
{
	BfGCScanRange(ptr, size);
}

void BfGCObjectDeleted(bf::System::Object* obj)
{
	bool wantsCollect = false;
	{
		AutoCrit autoCrit(*gRawAllocCritSect);
		BfRawAllocInfo* allocInfo = NULL;
		if (!gRawAllocs->TryGetValue(obj, &allocInfo))
		{
			free(obj);
			return;
		}
		gGCDeletedSinceCollect += allocInfo->mSize;
		wantsCollect = (gGCFreeTrigger >= 0) && (gGCDeletedSinceCollect >= gGCFreeTrigger);
	}
	if (wantsCollect)
		BfGCCollect(true);
}

#else

void BfGCInit()
{
}

void BfGCStopCollecting()
{
}

void BfGCCollect(bool async)
{
}

int32 BfGCCollectTestLeaks(void* stackStart, const char** outReport)
{
	return 0;
}

void BfGCSetAutoCollectPeriod(intptr periodMS)
{
}

void BfGCSetCollectFreeThreshold(intptr freeBytes)
{
}

void BfGCReportTLSMember(void* ptr, void* markFunc)
{
}

void BfGCAddStackMarkableObject(bf::System::Object* obj)
{
}

void BfGCRemoveStackMarkableObject(bf::System::Object* obj)
{
}

void BfGCAddPendingThread(void* internalThread)
{
}

void BfGCMarkObject(bf::System::Object* obj)
{
}

void BfGCMarkRange(void* ptr, intptr size)
{
}

void BfGCObjectDeleted(bf::System::Object* obj)
{
}

#endif

#endif