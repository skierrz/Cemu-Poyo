#include "Cafe/OS/common/OSCommon.h"
#include "Cafe/IOSU/kernel/iosu_kernel.h"
#include "Cafe/HW/Espresso/Const.h"
#include "Cafe/HW/Espresso/PPCCallback.h"
#include "Cafe/HW/MMU/MMU.h"
#include "Cafe/Online/OnlinePlugin.h"
#include "coreinit_MessageQueue.h"
#include "coreinit_IPC.h"
#include "util/helpers/fspinlock.h"
#include "Cafe/Rollback/Rollback.h"
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace coreinit
{
	static constexpr inline size_t IPC_NUM_RESOURCE_BUFFERS = 0x30;
	static_assert(IPC_QUIESCE_CORE_COUNT == Espresso::CORE_COUNT);
	static_assert(IPC_QUIESCE_NUM_SLOTS == IPC_NUM_RESOURCE_BUFFERS);
	
	struct IPCResourceBuffer
	{
		IPCCommandBody commandBody;
		uint8 bufferData[0x80 - 0x48];
	};
	
	static_assert(sizeof(IPCCommandBody) == 0x48);
	static_assert(sizeof(IPCResourceBuffer) == 0x80);

	struct IPCResourceBufferDescriptor
	{
		/* +0x00 */ uint32be IsAllocated;
		/* +0x04 */ MEMPTR<OSMessageQueue> asyncMsgQueue; // optional, if set a message will be sent to this queue...
		/* +0x08 */ MEMPTR<void> asyncResultFunc; // ...otherwise this is checked and delegated to the IPC threads. If false, only eventSynchronousIPC will be signaled. If true, a message will be sent to the per-core ipc queue
		/* +0x0C */ MEMPTR<void> asyncResultUserParam;
		/* +0x10 */ uint32 ukn10;
		/* +0x14 */ MEMPTR<IPCResourceBuffer> resourcePtr;
		/* +0x18 */ OSEvent eventSynchronousIPC;
	};

	static_assert(sizeof(IPCResourceBufferDescriptor) == 0x3C);

	struct IPCBufferFIFO
	{
		sint32be writeIndex;
		sint32be readIndex;
		sint32be numQueuedEntries;
		sint32be mostQueuedEntries;
		MEMPTR<IPCResourceBufferDescriptor> ringbufferArray[IPC_NUM_RESOURCE_BUFFERS];

		void Init()
		{
			writeIndex = 0;
			readIndex = -1;
			numQueuedEntries = 0;
			mostQueuedEntries = 0;
			for (size_t i = 0; i < IPC_NUM_RESOURCE_BUFFERS; i++)
				ringbufferArray[i] = nullptr;
		}

		void Push(IPCResourceBufferDescriptor* descriptor)
		{
			cemu_assert(readIndex != writeIndex); // if equal, fifo is full (should not happen as there not more buffers than ringbuffer entries)
			ringbufferArray[writeIndex] = descriptor;
			if (readIndex < 0)
				readIndex = writeIndex;
			writeIndex = (writeIndex + 1) % IPC_NUM_RESOURCE_BUFFERS;
			++numQueuedEntries;
			if (numQueuedEntries > mostQueuedEntries)
				mostQueuedEntries = numQueuedEntries;
		}

		IPCResourceBufferDescriptor* Pop()
		{
			if (numQueuedEntries == 0)
				return nullptr;
			IPCResourceBufferDescriptor* r = ringbufferArray[readIndex].GetPtr();
			--numQueuedEntries;
			if (numQueuedEntries == 0)
				readIndex = -1;
			else
				readIndex = (readIndex + 1) % IPC_NUM_RESOURCE_BUFFERS;
			return r;
		}
	};

	struct IPCDriverCOSKernelCommunicationArea
	{
		uint32be numAvailableResponses;
		MEMPTR<IPCCommandBody> responseArray[11];
	};

	static_assert(sizeof(IPCDriverCOSKernelCommunicationArea) == 0x30);

	struct alignas(64) IPCDriver
	{
		betype<IPCDriverState> state;
		uint32 ukn04;
		uint32 coreIndex;
		uint32 writeIndexCmd020;
		MEMPTR<IPCResourceBuffer> resourceBuffers;

		/* 0x16C */ IPCBufferFIFO fifoFreeBuffers;
		/* 0x23C */ IPCBufferFIFO fifoBuffersInFlight;

		/* 0x334 */ uint32 resourceBuffersInitialized;
		/* 0x338 */ IPCDriverCOSKernelCommunicationArea kernelSharedArea; // this is passed to system call 0x1E00 (IPCOpen)

		/* 0x3FC */ IPCResourceBufferDescriptor resBufferDescriptor[IPC_NUM_RESOURCE_BUFFERS];
	};

	//static_assert(sizeof(IPCDriverInstance) == 0x1740);

	CafeStaticVar<IPCResourceBuffer, IPC_NUM_RESOURCE_BUFFERS * Espresso::CORE_COUNT, 0x40> s_ipcResourceBuffers{coreinit::g_coreinitStaticData};
	CafeStaticVar<IPCDriver, Espresso::CORE_COUNT, 0x40> s_ipcDriver{coreinit::g_coreinitStaticData};

	IPCDriver& IPCDriver_GetByCore(uint32 coreIndex)
	{
		cemu_assert_debug(coreIndex >= 0 && coreIndex < (uint32)Espresso::CORE_COUNT);
		return s_ipcDriver[coreIndex];
	}

	void IPCDriver_InitForCore(uint32 coreIndex)
	{
		IPCDriver& ipcDriver = IPCDriver_GetByCore(coreIndex);
		ipcDriver.coreIndex = coreIndex;
		ipcDriver.state = IPCDriverState::INITIALIZED;
		ipcDriver.resourceBuffers = s_ipcResourceBuffers.GetPtr() + IPC_NUM_RESOURCE_BUFFERS * coreIndex;
		ipcDriver.resourceBuffersInitialized = 0;
		// setup resource descriptors
		for (size_t i = 0; i < IPC_NUM_RESOURCE_BUFFERS; i++)
		{
			ipcDriver.resBufferDescriptor[i].resourcePtr = ipcDriver.resourceBuffers.GetPtr() + i;
			ipcDriver.resBufferDescriptor[i].asyncResultFunc = nullptr;
			ipcDriver.resBufferDescriptor[i].asyncResultUserParam = nullptr;
		}
		ipcDriver.resourceBuffersInitialized = 1;
		// setup resource buffer FIFOs
		ipcDriver.fifoFreeBuffers.Init();
		ipcDriver.fifoBuffersInFlight.Init();
		for (size_t i = 0; i < IPC_NUM_RESOURCE_BUFFERS; i++)
			ipcDriver.fifoFreeBuffers.Push(ipcDriver.resBufferDescriptor + i);
	}

	IPCResourceBufferDescriptor* IPCDriver_AllocateResource(IPCDriver* ipcDriver, IOSDevHandle devHandle, IPCCommandId cmdId, OSMessageQueue* asyncMessageQueue, MEMPTR<void> asyncResultFunc, MEMPTR<void> asyncResultUserParam)
	{
		cemu_assert_debug(ipcDriver->coreIndex == OSGetCoreId());
		IPCResourceBufferDescriptor* descriptor = nullptr;
		while (true) 
		{
			descriptor = ipcDriver->fifoFreeBuffers.Pop();
			if (!descriptor)
			{
				cemuLog_log(LogType::Force, "IPCDriver: Exceeded free resources");
				OSYieldThread();
				cemu_assert_unimplemented(); // we should wait for an event instead of busylooping
			}
			else
				break;
		}
		cemu_assert_debug(descriptor >= ipcDriver->resBufferDescriptor && descriptor < ipcDriver->resBufferDescriptor + IPC_NUM_RESOURCE_BUFFERS);
		cemu_assert_debug(descriptor->resourcePtr.GetPtr() >= ipcDriver->resourceBuffers.GetPtr() && descriptor->resourcePtr.GetPtr() < (ipcDriver->resourceBuffers.GetPtr() + IPC_NUM_RESOURCE_BUFFERS));
		IPCResourceBuffer* res = descriptor->resourcePtr;
		IPCCommandBody& cmdBody = res->commandBody;

		descriptor->IsAllocated = 1;
		descriptor->asyncMsgQueue = asyncMessageQueue;
		descriptor->asyncResultFunc = asyncResultFunc;
		descriptor->asyncResultUserParam = asyncResultUserParam;

		cmdBody.cmdId = cmdId;
		cmdBody.ukn0C = 0;
		cmdBody.ukn14 = 0;
		cmdBody.result = 0;
		cmdBody.devHandle = devHandle;

		return descriptor;
	}

	void IPCDriver_ReleaseResource(IPCDriver* ipcDriver, IPCResourceBufferDescriptor* requestDescriptor)
	{
		requestDescriptor->IsAllocated = 0;
		ipcDriver->fifoFreeBuffers.Push(requestDescriptor);
	}

	/* IPC threads */

	CafeStaticVar<OSThread_t, Espresso::CORE_COUNT> gIPCThread{coreinit::g_coreinitStaticData};
	CafeStaticVar<uint8, 0x4000 * Espresso::CORE_COUNT> _gIPCThreadStack{coreinit::g_coreinitStaticData};
	CafeStaticVar<uint8, 0x18 * Espresso::CORE_COUNT> _gIPCThreadNameStorage{coreinit::g_coreinitStaticData};
	CafeStaticVar<OSMessageQueue, Espresso::CORE_COUNT> gIPCThreadMsgQueue{coreinit::g_coreinitStaticData};
	CafeStaticVar<OSMessage, Espresso::CORE_COUNT * IPC_NUM_RESOURCE_BUFFERS> _gIPCThreadSemaphoreStorage{coreinit::g_coreinitStaticData};

	// handler thread for asynchronous callbacks for IPC responses
	void __IPCDriverThreadFunc(PPCInterpreter_t* hCPU)
	{
		uint32 coreIndex = OSGetCoreId();
		while (true)
		{
			OSMessage msg;
			OSReceiveMessage(gIPCThreadMsgQueue.GetPtr() + coreIndex, &msg, OS_MESSAGE_BLOCK);
			cemu_assert(msg.data2 == 1); // type must be callback
			MEMPTR<void> cbFunc{ msg.message };
			cemu_assert(cbFunc != nullptr);
			PPCCoreCallback(cbFunc.GetPtr(), (uint32)msg.data0, (uint32)msg.data1);
		}
		osLib_returnFromFunction(hCPU, 0);
	}

	void IPCDriver_InitIPCThread(uint32 coreIndex)
	{
		// create a thread with 0x4000 stack space
		// and a message queue large enough to hold the maximum number of commands (IPC_NUM_RESOURCE_BUFFERS)
		OSInitMessageQueue(gIPCThreadMsgQueue.GetPtr() + coreIndex, _gIPCThreadSemaphoreStorage.GetPtr() + coreIndex * IPC_NUM_RESOURCE_BUFFERS, IPC_NUM_RESOURCE_BUFFERS);
		OSThread_t* ipcThread = gIPCThread.GetPtr() + coreIndex;
		__OSCreateThreadType(ipcThread, PPCInterpreter_makeCallableExportDepr(__IPCDriverThreadFunc), 0, nullptr, _gIPCThreadStack.GetPtr() + 0x4000 * coreIndex + 0x4000, 0x4000, 15, (1 << coreIndex), OSThread_t::THREAD_TYPE::TYPE_DRIVER);
		sprintf((char*)_gIPCThreadNameStorage.GetPtr()+coreIndex*0x18, "{SYS IPC Core %d}", coreIndex);
		OSSetThreadName(ipcThread, (char*)_gIPCThreadNameStorage.GetPtr() + coreIndex * 0x18);
		OSResumeThread(ipcThread);
	}

	/* coreinit IOS_* API */

	// PPC kernel IPC state for the current title
	static FSpinlock s_ipcKernelLock;
	static std::vector<IOSDevHandle> s_openIOSHandles;
	static std::unordered_set<IOSDevHandle> s_fsaHandles;
	static std::unordered_map<IOSDevHandle, std::string> s_handlePaths;
	static uint32 s_pendingOpenClose{0};
	static std::atomic_bool s_ipcShutdown{false};
	static IPCQuiesceCoordinator s_ipcQuiesce;

	// Host-side per-request proxy passed to IOSU so IOSU writes response results
	// into host memory and returns the unique proxy pointer back to coreinit.
	// Enables exact monotonic (epoch, reqId) matching across out-of-order replies
	// and prevents stale or mid-snapshot IOSU replies from touching guest RAM
	// with zero modifications inside src/Cafe/IOSU/.
	struct TrackedIPCCommand
	{
		IPCCommandBody hostBody{};
		IPCCommandBody* guestBody = nullptr;
		uint32 coreIndex = 0;
		size_t slotIndex = IPC_NUM_RESOURCE_BUFFERS;
		IPCRequestToken token{};
		bool isExcludedAudio = false;
		MEMPTR<OSMessageQueue> asyncMsgQueue = nullptr;
		MEMPTR<void> asyncResultFunc = nullptr;
		MEMPTR<void> asyncResultUserParam = nullptr;
	};

	static std::mutex s_ipcTrackedMtx;
	static std::unordered_map<const IPCCommandBody*, std::unique_ptr<TrackedIPCCommand>> s_trackedCommands;

	static bool IPCCommandToSlotIndex(IPCDriver& ipcDriver, const IPCCommandBody* command, size_t& outSlotIndex)
	{
		const IPCResourceBuffer* base = ipcDriver.resourceBuffers.GetPtr();
		if (!base || !command)
			return false;
		const uintptr_t baseAddr = reinterpret_cast<uintptr_t>(base);
		const uintptr_t cmdAddr = reinterpret_cast<uintptr_t>(command);
		const uintptr_t endAddr = baseAddr + IPC_NUM_RESOURCE_BUFFERS * sizeof(IPCResourceBuffer);
		if (cmdAddr < baseAddr || cmdAddr >= endAddr)
			return false;
		const uintptr_t offset = cmdAddr - baseAddr;
		if ((offset % sizeof(IPCResourceBuffer)) != 0)
			return false;
		outSlotIndex = static_cast<size_t>(offset / sizeof(IPCResourceBuffer));
		return true;
	}

	static void IPCSubmitFromKernel(uint32 coreIndex,
	                                IPCCommandBody* command,
	                                bool isLongLivedListener = false,
	                                bool isExcludedAudio = false,
	                                const IPCResourceBufferDescriptor* descriptor = nullptr)
	{
		if (command->cmdId == IPCCommandId::IOS_OPEN || command->cmdId == IPCCommandId::IOS_CLOSE)
		{
			std::lock_guard lock(s_ipcKernelLock);
			++s_pendingOpenClose;
		}
		IPCCommandBody* submitBody = command;
		if (coreIndex < Espresso::CORE_COUNT)
		{
			IPCDriver& ipcDriver = IPCDriver_GetByCore(coreIndex);
			size_t slotIndex = 0;
			if (IPCCommandToSlotIndex(ipcDriver, command, slotIndex))
			{
				const IPCRequestToken tok = s_ipcQuiesce.OnSubmit(coreIndex, slotIndex, isLongLivedListener, isExcludedAudio);
				auto tracked = std::make_unique<TrackedIPCCommand>();
				tracked->hostBody = *command;
				tracked->guestBody = command;
				tracked->coreIndex = coreIndex;
				tracked->slotIndex = slotIndex;
				tracked->token = tok;
				tracked->isExcludedAudio = isExcludedAudio;
				if (descriptor)
				{
					tracked->asyncMsgQueue = descriptor->asyncMsgQueue;
					tracked->asyncResultFunc = descriptor->asyncResultFunc;
					tracked->asyncResultUserParam = descriptor->asyncResultUserParam;
				}
				submitBody = &tracked->hostBody;
				{
					std::lock_guard lock(s_ipcTrackedMtx);
					s_trackedCommands.emplace(submitBody, std::move(tracked));
				}
			}
		}
		iosu::kernel::IPCSubmitFromCOS(coreIndex, submitBody);
	}

	void _IPCDriver_SubmitCmdAllQueued(IPCDriver& ipcDriver)
	{
		// on COS, submitted commands first go to the COS kernel via syscall 0x2000, where they are processed, copied and queued again
		// we skip all of this and just pass our IPC commands directly to the IOSU kernel handler HLE function
		// important: IOSU needs to know which PPC core sent the command, so that it can also notify the same core about the result
		ipcDriver.state = IPCDriverState::SUBMITTING;
		while (true)
		{
			IPCResourceBufferDescriptor* res = ipcDriver.fifoBuffersInFlight.Pop();
			if (!res)
				break;
			// resolve pointers
			switch (res->resourcePtr->commandBody.cmdId)
			{
			case IPCCommandId::IOS_OPEN:
				res->resourcePtr->commandBody.args[0] = res->resourcePtr->commandBody.ppcVirt0.GetMPTR();
				break;
			case IPCCommandId::IOS_CLOSE:
				break;
			case IPCCommandId::IOS_IOCTL:
				res->resourcePtr->commandBody.args[1] = res->resourcePtr->commandBody.ppcVirt0.GetMPTR();
				res->resourcePtr->commandBody.args[3] = res->resourcePtr->commandBody.ppcVirt1.GetMPTR();
				break;
			case IPCCommandId::IOS_IOCTLV:
				res->resourcePtr->commandBody.args[3] = res->resourcePtr->commandBody.ppcVirt0.GetMPTR();
				break;
			default:
				cemu_assert_unimplemented();
				break;
			}
			bool isLongLivedListener = false;
			bool isExcludedAudio = false;
			if (res->asyncResultFunc != nullptr || res->asyncMsgQueue != nullptr)
			{
				bool isFsa = false;
				{
					std::lock_guard lock(s_ipcKernelLock);
					const IOSDevHandle dh = res->resourcePtr->commandBody.devHandle.value();
					isFsa = s_fsaHandles.count(dh) != 0;
					if (auto it = s_handlePaths.find(dh); it != s_handlePaths.end() && IsLongLivedListenerDevicePath(it->second))
						isLongLivedListener = true;
				}
				if (isFsa && !isLongLivedListener && OnlinePlugin::IsRollbackFreeAudioActive())
				{
					uint32_t curThreadVa = 0u;
					if (OSThread_t* curThr = OSGetCurrentThread(); curThr && MMU_IsInPPCMemorySpace(curThr))
						curThreadVa = memory_getVirtualOffsetFromPointer(curThr);
					isExcludedAudio = OnlinePlugin::IsExcludedAudioIpcRequest(curThreadVa, res->asyncResultUserParam.GetMPTR());
				}
			}
			IPCSubmitFromKernel(ipcDriver.coreIndex, &res->resourcePtr->commandBody, isLongLivedListener, isExcludedAudio, res);
		}
		ipcDriver.state = IPCDriverState::READY;
	}

	void _IPCDriver_SubmitCmd(IPCDriver& ipcDriver, IPCResourceBufferDescriptor* requestDescriptor)
	{
		if (requestDescriptor->asyncResultFunc == nullptr)
			OSInitEvent(&requestDescriptor->eventSynchronousIPC, OSEvent::EVENT_STATE::STATE_NOT_SIGNALED, OSEvent::EVENT_MODE::MODE_AUTO);
		const bool isAsync = Rollback::IsActive() &&
			(requestDescriptor->asyncResultFunc != nullptr || requestDescriptor->asyncMsgQueue != nullptr);
		bool isFsa = false;
		bool isLongLivedListener = false;
		if (isAsync)
		{
			std::lock_guard lock(s_ipcKernelLock);
			const IOSDevHandle dh = requestDescriptor->resourcePtr->commandBody.devHandle.value();
			isFsa = s_fsaHandles.count(dh) != 0;
			if (auto it = s_handlePaths.find(dh); it != s_handlePaths.end() && IsLongLivedListenerDevicePath(it->second))
				isLongLivedListener = true;
		}
		ipcDriver.fifoBuffersInFlight.Push(requestDescriptor);
		cemu_assert_debug(ipcDriver.state == IPCDriverState::READY || ipcDriver.state == IPCDriverState::INITIALIZED);
		_IPCDriver_SubmitCmdAllQueued(ipcDriver);
		if (isAsync && !isLongLivedListener)
		{
			// Host-wait for IOSU reply so async IPC completes in 0 virtual cycles deterministically.
			// FSA waits unconditionally; other IOSU services use a 50ms cap in case of long-lived listeners.
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
			while (requestDescriptor->IsAllocated != 0)
			{
				if (!isFsa && std::chrono::steady_clock::now() >= deadline)
					break;
				std::this_thread::sleep_for(std::chrono::microseconds(25));
			}
		}
	}

	uint32 _IPCDriver_WaitForResultAndRelease(IPCDriver& ipcDriver, IPCResourceBufferDescriptor* requestDescriptor)
	{
		if (Rollback::IsActive())
		{
			while (requestDescriptor->eventSynchronousIPC.state.value() != OSEvent::EVENT_STATE::STATE_SIGNALED)
				std::this_thread::sleep_for(std::chrono::microseconds(25));
			requestDescriptor->eventSynchronousIPC.state = OSEvent::EVENT_STATE::STATE_NOT_SIGNALED;
		}
		else
		{
			OSWaitEvent(&requestDescriptor->eventSynchronousIPC);
		}
		uint32 r = requestDescriptor->resourcePtr->commandBody.result;
		IPCDriver_ReleaseResource(&ipcDriver, requestDescriptor);
		return r;
	}

	void IPCDriver_HandleResponse(IPCDriver& ipcDriver, IPCCommandBody* res, uint32 ppcCoreIndex)
	{
		size_t index = 0;
		const bool validSlot = IPCCommandToSlotIndex(ipcDriver, res, index);
		cemu_assert(validSlot && index < IPC_NUM_RESOURCE_BUFFERS);
		IPCResourceBufferDescriptor* descriptor = ipcDriver.resBufferDescriptor + index;
		if (descriptor->IsAllocated == 0)
		{
			// Defense-in-depth: never trigger __debugbreak() (0x80000003) if a late reply
			// arrives for a descriptor whose guest RAM state was rewound by a snapshot restore.
			cemuLog_log(LogType::Force, "[IPC] Dropping stale response on core {} slot {} (IsAllocated=0, epoch={})",
				ppcCoreIndex, index, s_ipcQuiesce.GetSnapshotEpoch());
			return;
		}
		if (descriptor->asyncMsgQueue != nullptr)
		{
			OSMessage msg;
			msg.message = 0;
			msg.data0 = res->result;
			msg.data1 = descriptor->asyncResultUserParam.GetMPTR();
			msg.data2 = 0;
			sint32 r = OSSendMessage(descriptor->asyncMsgQueue.GetPtr(), &msg, 0);
			cemu_assert(r != 0);
			IPCDriver_ReleaseResource(&ipcDriver, descriptor);
			return;
		}
		if (descriptor->asyncResultFunc != nullptr)
		{
			OSMessage msg;
			msg.message = descriptor->asyncResultFunc.GetMPTR();
			msg.data0 = res->result;
			msg.data1 = descriptor->asyncResultUserParam.GetMPTR();
			msg.data2 = 1;
			sint32 r = OSSendMessage(gIPCThreadMsgQueue.GetPtr() + ppcCoreIndex, &msg, 0);
			cemu_assert(r != 0);
			IPCDriver_ReleaseResource(&ipcDriver, descriptor);
			return;
		}
		// signal event for synchronous IPC
		OSSignalEvent(&descriptor->eventSynchronousIPC);
	}

	// handles responses queued in shared region
	void IPCDriver_KernelCallback(IPCDriver& ipcDriver)
	{
		cemu_assert_debug(ipcDriver.kernelSharedArea.numAvailableResponses != 0);
		for (uint32 i = 0; i < ipcDriver.kernelSharedArea.numAvailableResponses; i++)
			IPCDriver_HandleResponse(ipcDriver, ipcDriver.kernelSharedArea.responseArray[i], ipcDriver.coreIndex);
		ipcDriver.kernelSharedArea.numAvailableResponses = 0;
	}

	static void EnsureIpcMsgQueueWritable(OSMessageQueue* q, uint32 ppcCoreIndex)
	{
		if (!q)
			return;
		Rollback::EnsureWritable(q, sizeof(OSMessageQueue));
		if (OSMessage* arr = q->msgArray.GetPtr(); arr != nullptr && q->msgCount.value() > 0)
			Rollback::EnsureWritable(arr, static_cast<size_t>(q->msgCount.value()) * sizeof(OSMessage));
		if (ppcCoreIndex < Espresso::CORE_COUNT)
			Rollback::EnsureWritable(gIPCThread.GetPtr() + ppcCoreIndex, sizeof(OSThread_t));
	}

	static void DeliverSurvivedExcludedAudioReply(uint32 ppcCoreIndex, const TrackedIPCCommand& tr)
	{
		if (tr.asyncMsgQueue != nullptr)
		{
			OSMessageQueue* q = tr.asyncMsgQueue.GetPtr();
			EnsureIpcMsgQueueWritable(q, ppcCoreIndex);
			OSMessage msg;
			msg.message = 0;
			msg.data0 = tr.hostBody.result;
			msg.data1 = tr.asyncResultUserParam.GetMPTR();
			msg.data2 = 0;
			sint32 r = OSSendMessage(q, &msg, 0);
			if (r == 0)
				cemuLog_log(LogType::Force, "[IPC] Warning: failed to deliver survived excluded audio msgQueue reply on core {}", ppcCoreIndex);
			return;
		}
		if (tr.asyncResultFunc != nullptr && ppcCoreIndex < Espresso::CORE_COUNT)
		{
			OSMessageQueue* q = gIPCThreadMsgQueue.GetPtr() + ppcCoreIndex;
			EnsureIpcMsgQueueWritable(q, ppcCoreIndex);
			OSMessage msg;
			msg.message = tr.asyncResultFunc.GetMPTR();
			msg.data0 = tr.hostBody.result;
			msg.data1 = tr.asyncResultUserParam.GetMPTR();
			msg.data2 = 1;
			sint32 r = OSSendMessage(q, &msg, 0);
			if (r == 0)
				cemuLog_log(LogType::Force, "[IPC] Warning: failed to deliver survived excluded audio callback on core {}", ppcCoreIndex);
		}
	}

	// called by our HLE'd IOSU directly
	void IPCDriver_NotifyResponses(uint32 ppcCoreIndex, IPCCommandBody** responseArray, uint32 numResponses)
	{
		cemu_assert(numResponses < 11);
		std::unique_ptr<TrackedIPCCommand> ownedTracked[11];
		{
			std::lock_guard lock(s_ipcTrackedMtx);
			for (uint32 i = 0; i < numResponses; i++)
			{
				auto it = s_trackedCommands.find(responseArray[i]);
				if (it != s_trackedCommands.end())
				{
					ownedTracked[i] = std::move(it->second);
					s_trackedCommands.erase(it);
				}
			}
		}
		{
			std::lock_guard lock(s_ipcKernelLock);
			for (uint32 i = 0; i < numResponses; i++)
			{
				const auto& response = *responseArray[i];
				if (response.cmdId == IPCCommandId::IOS_OPEN || response.cmdId == IPCCommandId::IOS_CLOSE)
				{
					cemu_assert(s_pendingOpenClose != 0);
					--s_pendingOpenClose;
					if (!IOS_ResultIsError((IOS_ERROR)response.result.value()))
					{
						if (response.cmdId == IPCCommandId::IOS_OPEN)
							s_openIOSHandles.push_back(response.result);
						else
							std::erase(s_openIOSHandles, response.devHandle.value());
					}
				}
			}
			if (s_ipcShutdown.load())
				return;
		}

		IPCDriver& ipcDriver = IPCDriver_GetByCore(ppcCoreIndex);
		size_t slotIndices[11]{};
		IPCRequestToken tokens[11]{};
		bool allHaveTokens = (numResponses > 0);
		for (uint32 i = 0; i < numResponses; i++)
		{
			if (ownedTracked[i])
			{
				slotIndices[i] = ownedTracked[i]->slotIndex;
				tokens[i] = ownedTracked[i]->token;
			}
			else
			{
				allHaveTokens = false;
				size_t slotIdx = IPC_NUM_RESOURCE_BUFFERS;
				IPCCommandToSlotIndex(ipcDriver, responseArray[i], slotIdx);
				slotIndices[i] = slotIdx;
			}
		}

		uint32 liveIndices[11]{};
		bool survivedRestore[11]{};
		uint32 numLive = 0;
		uint32 droppedStale = 0;
		// Filter stale pre-restore replies using exact monotonic (epoch, reqId) tokens
		// and wait for any active RAM snapshot capture barrier before touching guest RAM.
		// Reply delivery acquires the scheduler lock, so s_ipcKernelLock and s_ipcQuiesce are not held across it.
		if (allHaveTokens)
			s_ipcQuiesce.PrepareReplyDeliveryWithTokens(ppcCoreIndex, slotIndices, tokens, numResponses, liveIndices, numLive, droppedStale, survivedRestore);
		else
			s_ipcQuiesce.PrepareReplyDelivery(ppcCoreIndex, slotIndices, numResponses, liveIndices, numLive, droppedStale);
		if (droppedStale > 0)
		{
			cemuLog_log(LogType::Force, "[IPC] Dropped {} stale IOSU response(s) on core {} (epoch={})",
				droppedStale, ppcCoreIndex, s_ipcQuiesce.GetSnapshotEpoch());
		}
		if (numLive == 0)
			return;

		uint32 normalCount = 0;
		for (uint32 i = 0; i < numLive; i++)
		{
			const uint32 srcIdx = liveIndices[i];
			if (allHaveTokens && survivedRestore[i] && ownedTracked[srcIdx])
			{
				TrackedIPCCommand* tr = ownedTracked[srcIdx].get();
				IPCResourceBufferDescriptor* desc =
					(tr->slotIndex < IPC_NUM_RESOURCE_BUFFERS) ? (ipcDriver.resBufferDescriptor + tr->slotIndex) : nullptr;
				const bool slotStillOwned =
					desc != nullptr &&
					desc->IsAllocated != 0 &&
					desc->asyncMsgQueue == tr->asyncMsgQueue &&
					desc->asyncResultFunc == tr->asyncResultFunc &&
					desc->asyncResultUserParam == tr->asyncResultUserParam;
				if (slotStillOwned && tr->guestBody)
				{
					Rollback::EnsureWritable(tr->guestBody, sizeof(IPCCommandBody));
					tr->guestBody->result = tr->hostBody.result;
					ipcDriver.kernelSharedArea.responseArray[normalCount++] = tr->guestBody;
				}
				else
				{
					DeliverSurvivedExcludedAudioReply(ppcCoreIndex, *tr);
				}
			}
			else if (ownedTracked[srcIdx] && ownedTracked[srcIdx]->guestBody)
			{
				ownedTracked[srcIdx]->guestBody->result = ownedTracked[srcIdx]->hostBody.result;
				ipcDriver.kernelSharedArea.responseArray[normalCount++] = ownedTracked[srcIdx]->guestBody;
			}
			else
			{
				ipcDriver.kernelSharedArea.responseArray[normalCount++] = responseArray[srcIdx];
			}
		}
		if (normalCount > 0)
		{
			ipcDriver.kernelSharedArea.numAvailableResponses = normalCount;
			IPCDriver_KernelCallback(ipcDriver);
		}

		s_ipcQuiesce.FinishReplyDelivery();
	}

	IPCQuiesceResult IPC_QuiesceForSnapshot(std::chrono::milliseconds timeout,
	                                        bool advanceEpoch,
	                                        bool preserveExcludedAudio,
	                                        std::chrono::milliseconds audioFsTimeout)
	{
		return s_ipcQuiesce.QuiesceForSnapshot(timeout, advanceEpoch, preserveExcludedAudio, audioFsTimeout);
	}

	void IPC_CollectPendingExcludedAudioCallbacks(std::span<const std::pair<uint32_t, uint32_t>> excludedRam,
	                                              std::vector<SavedExcludedAudioIpcCallback>& out)
	{
		out.clear();
		if (excludedRam.empty())
			return;
		auto inExcluded = [&](uint32_t va) noexcept -> bool {
			for (const auto& [b, e] : excludedRam)
			{
				if (va >= b && va < e)
					return true;
			}
			return false;
		};
		for (uint32_t core = 0; core < Espresso::CORE_COUNT; ++core)
		{
			OSMessageQueue* q = gIPCThreadMsgQueue.GetPtr() + core;
			if (!q)
				continue;
			const uint32_t msgCount = q->msgCount.value();
			const uint32_t usedCount = q->usedCount.value();
			const uint32_t firstIndex = q->firstIndex.value();
			OSMessage* arr = q->msgArray.GetPtr();
			if (!arr || msgCount == 0u || usedCount == 0u || usedCount > msgCount)
				continue;
			for (uint32_t i = 0; i < usedCount; ++i)
			{
				const OSMessage& m = arr[(firstIndex + i) % msgCount];
				if (m.data2.value() == 1u && m.message.value() != 0u && inExcluded(m.data1.value()))
				{
					SavedExcludedAudioIpcCallback saved{};
					saved.coreIndex = core;
					saved.message = m.message.value();
					saved.data0 = m.data0.value();
					saved.data1 = m.data1.value();
					saved.data2 = m.data2.value();
					out.push_back(saved);
				}
			}
		}
	}

	void IPC_RestoreMissingExcludedAudioCallbacks(const std::vector<SavedExcludedAudioIpcCallback>& saved)
	{
		if (saved.empty())
			return;
		for (const auto& cb : saved)
		{
			if (cb.coreIndex >= Espresso::CORE_COUNT)
				continue;
			OSMessageQueue* q = gIPCThreadMsgQueue.GetPtr() + cb.coreIndex;
			if (!q)
				continue;
			const uint32_t msgCount = q->msgCount.value();
			const uint32_t usedCount = q->usedCount.value();
			const uint32_t firstIndex = q->firstIndex.value();
			OSMessage* arr = q->msgArray.GetPtr();
			if (!arr || msgCount == 0u || usedCount > msgCount)
				continue;
			bool alreadyQueued = false;
			for (uint32_t i = 0; i < usedCount; ++i)
			{
				const OSMessage& m = arr[(firstIndex + i) % msgCount];
				if (m.message.value() == cb.message &&
				    m.data0.value() == cb.data0 &&
				    m.data1.value() == cb.data1 &&
				    m.data2.value() == cb.data2)
				{
					alreadyQueued = true;
					break;
				}
			}
			if (!alreadyQueued)
			{
				EnsureIpcMsgQueueWritable(q, cb.coreIndex);
				OSMessage msg;
				msg.message = cb.message;
				msg.data0 = cb.data0;
				msg.data1 = cb.data1;
				msg.data2 = cb.data2;
				(void)OSSendMessage(q, &msg, 0);
			}
		}
	}

	bool IPC_BeginRamSnapshotBarrier(std::chrono::milliseconds timeout)
	{
		return s_ipcQuiesce.BeginRamSnapshotBarrier(timeout);
	}

	void IPC_EndRamSnapshotBarrier()
	{
		s_ipcQuiesce.EndRamSnapshotBarrier();
	}

	IPCQuiesceStats IPC_GetQuiesceStats()
	{
		return s_ipcQuiesce.GetStats();
	}

	uint64_t IPC_GetSnapshotEpoch()
	{
		return s_ipcQuiesce.GetSnapshotEpoch();
	}

	// closes all IOS handles after PPC execution has stopped
	// IOSU services must finish or cancel pending requests before replying to Close
	void IPCCloseAllHandles()
	{
		cemu_assert_debug(!OSIsSchedulerActive());
		{
			std::lock_guard lock(s_ipcKernelLock);
			// stop delivering replies to coreinit, but keep updating the handle list
			s_ipcShutdown.store(true);
		}
		s_ipcQuiesce.SetShutdown(true);
		// wait for any coreinit reply delivery already in progress
		s_ipcQuiesce.WaitForActiveDeliveriesToDrain();
		std::unique_lock lock(s_ipcKernelLock);
		// wait for Open/Close replies; other requests may need Close to cancel them
		while (s_pendingOpenClose != 0)
		{
			lock.unlock();
			std::this_thread::yield();
			lock.lock();
		}
		auto handles = s_openIOSHandles;
		lock.unlock();

		for (IOSDevHandle handle : handles)
		{
			IPCCommandBody closeBody{};
			closeBody.cmdId = IPCCommandId::IOS_CLOSE;
			closeBody.devHandle = handle;
			auto nextLogTime = std::chrono::steady_clock::now() + std::chrono::seconds(8);
			IOS_ERROR result;
			do
			{
				IPCSubmitFromKernel(1, &closeBody);
				lock.lock();
				// keep waiting so closeBody stays valid until IOSU replies
				while (s_pendingOpenClose != 0)
				{
					lock.unlock();
					std::this_thread::yield();
					if (std::chrono::steady_clock::now() >= nextLogTime)
					{
						cemuLog_log(LogType::Force, "IPC: Still waiting for shutdown Close on handle {}", handle);
						nextLogTime = std::chrono::steady_clock::now() + std::chrono::seconds(8);
					}
					lock.lock();
				}
				result = (IOS_ERROR)closeBody.result.value();
				lock.unlock();
				if (result == IOS_ERROR_WOULD_BLOCK)
				{
					if (std::chrono::steady_clock::now() >= nextLogTime)
					{
						cemuLog_log(LogType::Force, "IPC: Still waiting to dispatch shutdown Close on handle {}", handle);
						nextLogTime = std::chrono::steady_clock::now() + std::chrono::seconds(8);
					}
					std::this_thread::yield();
				}
			}
			while (result == IOS_ERROR_WOULD_BLOCK);
			if (IOS_ResultIsError(result))
				cemuLog_log(LogType::Force, "IPC: Shutdown Close failed for handle {}: {}", handle, (sint32)result);
		}
	}

	void _IPCDriver_SetupCmd_IOSOpen(IPCDriver& ipcDriver, IPCResourceBufferDescriptor* requestDescriptor, const char* devicePath, uint32 flags)
	{
		// store the path in the buffer after the command body
		IPCResourceBuffer* resBuffer = requestDescriptor->resourcePtr;
		IPCCommandBody& cmdBody = resBuffer->commandBody;

		uint8* buffer = resBuffer->bufferData;
		size_t pathLen = strlen(devicePath);
		if (pathLen > 31)
		{
			cemuLog_log(LogType::Force, "IOS_Open(): Device path must not exceed 31 characters");
			cemu_assert_error();
		}
		memcpy(buffer, devicePath, pathLen + 1);

		cmdBody.ppcVirt0 = MEMPTR<void>(buffer).GetMPTR();
		cmdBody.args[0] = 0;
		cmdBody.args[1] = (uint32)(pathLen + 1);
		cmdBody.args[2] = flags;
	}

	IOS_ERROR _IPCDriver_SetupCmd_IOSIoctl(IPCDriver& ipcDriver, IPCResourceBufferDescriptor* requestDescriptor, uint32 requestId, void* ptrIn, uint32 sizeIn, void* ptrOut, uint32 sizeOut)
	{
		IPCCommandBody& cmdBody = requestDescriptor->resourcePtr->commandBody;
		cmdBody.args[0] = requestId;
		cmdBody.args[1] = MPTR_NULL; // set to ppcVirt0 later
		cmdBody.args[2] = sizeIn;
		cmdBody.args[3] = MPTR_NULL; // set to ppcVirt1 later
		cmdBody.args[4] = sizeOut;
		cmdBody.ppcVirt0 = MEMPTR<void>(ptrIn).GetMPTR();
		cmdBody.ppcVirt1 = MEMPTR<void>(ptrOut).GetMPTR();
		return IOS_ERROR_OK;
	}

	IOS_ERROR _IPCDriver_SetupCmd_IOSIoctlv(IPCDriver& ipcDriver, IPCResourceBufferDescriptor* requestDescriptor, uint32 requestId, uint32 numIn, uint32 numOut, IPCIoctlVector* vec)
	{
		IPCCommandBody& cmdBody = requestDescriptor->resourcePtr->commandBody;
		// set args
		cmdBody.ppcVirt0 = MEMPTR<void>(vec).GetMPTR();
		cmdBody.args[0] = requestId;
		cmdBody.args[1] = numIn;
		cmdBody.args[2] = numOut;
		cmdBody.args[3] = 0; // set to ppcVirt0 later
		return IOS_ERROR_OK;
	}

	IOSDevHandle IOS_Open(const char* devicePath, uint32 flags)
	{
		IPCDriver& ipcDriver = IPCDriver_GetByCore(OSGetCoreId());
		IPCResourceBufferDescriptor* ipcDescriptor = IPCDriver_AllocateResource(&ipcDriver, 0, IPCCommandId::IOS_OPEN, nullptr, nullptr, nullptr);
		_IPCDriver_SetupCmd_IOSOpen(ipcDriver, ipcDescriptor, devicePath, flags);
		_IPCDriver_SubmitCmd(ipcDriver, ipcDescriptor);
		uint32 r = _IPCDriver_WaitForResultAndRelease(ipcDriver, ipcDescriptor);
		if ((sint32)r >= 0 && devicePath)
		{
			std::lock_guard lock(s_ipcKernelLock);
			s_handlePaths[(IOSDevHandle)r] = devicePath;
			if (std::strcmp(devicePath, "/dev/fsa") == 0)
				s_fsaHandles.insert((IOSDevHandle)r);
		}
		return r;
	}

	IOS_ERROR IOS_Close(IOSDevHandle devHandle)
	{
		IPCDriver& ipcDriver = IPCDriver_GetByCore(OSGetCoreId());
		IPCResourceBufferDescriptor* ipcDescriptor = IPCDriver_AllocateResource(&ipcDriver, devHandle, IPCCommandId::IOS_CLOSE, nullptr, nullptr, nullptr);
		_IPCDriver_SubmitCmd(ipcDriver, ipcDescriptor);
		IOS_ERROR r = (IOS_ERROR)_IPCDriver_WaitForResultAndRelease(ipcDriver, ipcDescriptor);
		{
			std::lock_guard lock(s_ipcKernelLock);
			s_fsaHandles.erase(devHandle);
			s_handlePaths.erase(devHandle);
		}
		return r;
	}

	IOS_ERROR IOS_Ioctl(IOSDevHandle devHandle, uint32 requestId, void* ptrIn, uint32 sizeIn, void* ptrOut, uint32 sizeOut)
	{
		IPCDriver& ipcDriver = IPCDriver_GetByCore(OSGetCoreId());
		IPCResourceBufferDescriptor* ipcDescriptor = IPCDriver_AllocateResource(&ipcDriver, devHandle, IPCCommandId::IOS_IOCTL, nullptr, nullptr, nullptr);
		IOS_ERROR r = _IPCDriver_SetupCmd_IOSIoctl(ipcDriver, ipcDescriptor, requestId, ptrIn, sizeIn, ptrOut, sizeOut);
		if (r != IOS_ERROR_OK)
		{
			cemuLog_log(LogType::Force, "IOS_Ioctl failed due to bad parameters");
			IPCDriver_ReleaseResource(&ipcDriver, ipcDescriptor);
			return r;
		}
		_IPCDriver_SubmitCmd(ipcDriver, ipcDescriptor);
		r = (IOS_ERROR)_IPCDriver_WaitForResultAndRelease(ipcDriver, ipcDescriptor);
		return r;
	}

	IOS_ERROR IOS_IoctlAsync(IOSDevHandle devHandle, uint32 requestId, void* ptrIn, uint32 sizeIn, void* ptrOut, uint32 sizeOut, MEMPTR<void> asyncResultFunc, MEMPTR<void> asyncResultUserParam)
	{
		IPCDriver& ipcDriver = IPCDriver_GetByCore(OSGetCoreId());
		IPCResourceBufferDescriptor* ipcDescriptor = IPCDriver_AllocateResource(&ipcDriver, devHandle, IPCCommandId::IOS_IOCTL, nullptr, asyncResultFunc, asyncResultUserParam);
		IOS_ERROR r = _IPCDriver_SetupCmd_IOSIoctl(ipcDriver, ipcDescriptor, requestId, ptrIn, sizeIn, ptrOut, sizeOut);
		if (r != IOS_ERROR_OK)
		{
			cemuLog_log(LogType::Force, "IOS_Ioctl failed due to bad parameters");
			IPCDriver_ReleaseResource(&ipcDriver, ipcDescriptor);
			return r;
		}
		_IPCDriver_SubmitCmd(ipcDriver, ipcDescriptor);
		return r;
	}

	IOS_ERROR IOS_Ioctlv(IOSDevHandle devHandle, uint32 requestId, uint32 numIn, uint32 numOut, IPCIoctlVector* vec)
	{
		IPCDriver& ipcDriver = IPCDriver_GetByCore(OSGetCoreId());
		IPCResourceBufferDescriptor* ipcDescriptor = IPCDriver_AllocateResource(&ipcDriver, devHandle, IPCCommandId::IOS_IOCTLV, nullptr, nullptr, nullptr);
		IOS_ERROR r = _IPCDriver_SetupCmd_IOSIoctlv(ipcDriver, ipcDescriptor, requestId, numIn, numOut, vec);
		if (r != IOS_ERROR_OK)
		{
			cemuLog_log(LogType::Force, "IOS_Ioctlv failed due to bad parameters");
			IPCDriver_ReleaseResource(&ipcDriver, ipcDescriptor);
			return r;
		}
		_IPCDriver_SubmitCmd(ipcDriver, ipcDescriptor);
		r = (IOS_ERROR)_IPCDriver_WaitForResultAndRelease(ipcDriver, ipcDescriptor);
		return r;
	}

	IOS_ERROR IOS_IoctlvAsync(IOSDevHandle devHandle, uint32 requestId, uint32 numIn, uint32 numOut, IPCIoctlVector* vec, MEMPTR<void> asyncResultFunc, MEMPTR<void> asyncResultUserParam)
	{
		IPCDriver& ipcDriver = IPCDriver_GetByCore(OSGetCoreId());
		IPCResourceBufferDescriptor* ipcDescriptor = IPCDriver_AllocateResource(&ipcDriver, devHandle, IPCCommandId::IOS_IOCTLV, nullptr, asyncResultFunc, asyncResultUserParam);
		IOS_ERROR r = _IPCDriver_SetupCmd_IOSIoctlv(ipcDriver, ipcDescriptor, requestId, numIn, numOut, vec);
		if (r != IOS_ERROR_OK)
		{
			cemuLog_log(LogType::Force, "IOS_Ioctlv failed due to bad parameters");
			IPCDriver_ReleaseResource(&ipcDriver, ipcDescriptor);
			return r;
		}
		_IPCDriver_SubmitCmd(ipcDriver, ipcDescriptor);
		return r;
	}

	void MapIPCExports()
	{
		cafeExportRegister("coreinit", IOS_Open, LogType::PPC_IPC);
		cafeExportRegister("coreinit", IOS_Close, LogType::PPC_IPC);
		cafeExportRegister("coreinit", IOS_Ioctl, LogType::PPC_IPC);
		cafeExportRegister("coreinit", IOS_IoctlAsync, LogType::PPC_IPC);
		cafeExportRegister("coreinit", IOS_Ioctlv, LogType::PPC_IPC);
		cafeExportRegister("coreinit", IOS_IoctlvAsync, LogType::PPC_IPC);
	}

	void InitializeIPC()
	{
		{
			std::lock_guard lock(s_ipcKernelLock);
			cemu_assert(s_pendingOpenClose == 0 && s_ipcQuiesce.GetStats().activeReplyDeliveries == 0);
			s_openIOSHandles.clear();
			s_fsaHandles.clear();
			s_handlePaths.clear();
			s_ipcShutdown.store(false);
		}
		{
			std::lock_guard lock(s_ipcTrackedMtx);
			s_trackedCommands.clear();
		}
		s_ipcQuiesce.Reset();
		for (uint32 i = 0; i < Espresso::CORE_COUNT; i++)
		{
			IPCDriver_InitForCore(i);
			IPCDriver_InitIPCThread(i);
		}
	}

};
