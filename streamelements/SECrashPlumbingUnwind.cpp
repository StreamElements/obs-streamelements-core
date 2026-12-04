#include "SECrashPlumbingUnwind.hpp"

#if defined(_M_AMD64)

#include <psapi.h>
#include <cwchar>

static PVOID FunctionBaseOf(DWORD64 address)
{
	DWORD64 imageBase = 0;

	PRUNTIME_FUNCTION entry =
		RtlLookupFunctionEntry(address, &imageBase, NULL);

	if (!entry)
		return NULL;

	return (PVOID)(imageBase + entry->BeginAddress);
}

static bool IsPlumbingFrame(DWORD64 rip, const void *const *plumbing,
			    size_t plumbingCount)
{
	PVOID base = FunctionBaseOf(rip);

	if (!base)
		return false;

	for (size_t i = 0; i < plumbingCount; ++i) {
		if (!plumbing[i])
			continue;

		if (FunctionBaseOf((DWORD64)(uintptr_t)plumbing[i]) == base)
			return true;
	}

	return false;
}

static bool AdvanceContextPastPlumbingImpl(CONTEXT *context,
					   const void *const *plumbing,
					   size_t plumbingCount)
{
	CONTEXT work = *context;
	DWORD64 lastSp = work.Rsp;

	// Bounded: the door is five frames deep at most, so anything past a
	// handful means the walk is not describing the stack we think it is.
	for (int depth = 0; depth < 8; ++depth) {
		if (!IsPlumbingFrame(work.Rip, plumbing, plumbingCount))
			break;

		DWORD64 imageBase = 0;
		PRUNTIME_FUNCTION entry =
			RtlLookupFunctionEntry(work.Rip, &imageBase, NULL);

		if (!entry)
			return false;

		PVOID handlerData = NULL;
		DWORD64 establisherFrame = 0;

		RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, work.Rip, entry,
				 &work, &handlerData, &establisherFrame, NULL);

		// Stacks grow down, so a frame we unwound TO must sit above the
		// one we came from. Anything else means the walk is lost.
		if (!work.Rip || work.Rsp <= lastSp)
			return false;

		lastSp = work.Rsp;
	}

	// Never got clear of the listed functions, or nothing moved at all.
	if (IsPlumbingFrame(work.Rip, plumbing, plumbingCount) ||
	    work.Rip == context->Rip)
		return false;

	*context = work;
	return true;
}

bool SEIsCrashPlumbingFrame(DWORD64 instructionPointer,
			    const void *const *plumbing, size_t plumbingCount)
{
	if (!plumbing || !plumbingCount)
		return false;

	return IsPlumbingFrame(instructionPointer, plumbing, plumbingCount);
}

bool SEAdvanceContextPastPlumbing(CONTEXT *context, const void *const *plumbing,
				  size_t plumbingCount)
{
	if (!context || !plumbing || !plumbingCount)
		return false;

	// The stack this walks may be the reason the process is dying.
	__try {
		return AdvanceContextPastPlumbingImpl(context, plumbing,
						      plumbingCount);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return false;
	}
}

DWORD64 SEStackBoundaryBelowFrame(const CONTEXT *faultFrame)
{
	// No frame, or a stack pointer of zero, means there is nothing to
	// stand below. Zero is also the "no boundary" value the module
	// already understands, so the caller can fall back cleanly.
	if (!faultFrame || !faultFrame->Rsp)
		return 0;

	return faultFrame->Rsp - 1;
}

static bool IsExecutable(const MEMORY_BASIC_INFORMATION &memory)
{
	if (memory.State != MEM_COMMIT || (memory.Protect & PAGE_GUARD))
		return false;

	switch (memory.Protect & 0xff) {
	case PAGE_EXECUTE:
	case PAGE_EXECUTE_READ:
	case PAGE_EXECUTE_READWRITE:
	case PAGE_EXECUTE_WRITECOPY:
		return true;
	default:
		return false;
	}
}

static void VisitCrashFramesImpl(CONTEXT work, SECrashFrameVisitor visit,
				 void *data)
{
	ULONG_PTR low = 0, high = 0;
	GetCurrentThreadStackLimits(&low, &high);

	if (high <= low || high - low < sizeof(DWORD64))
		return;

	for (int depth = 0; depth < 128; ++depth) {
		const DWORD64 sp = work.Rsp;
		if (sp < low || sp > high - sizeof(DWORD64))
			return;

		MEMORY_BASIC_INFORMATION memory{};
		const bool executable = work.Rip &&
					VirtualQuery((const void *)work.Rip,
						     &memory, sizeof(memory)) &&
					IsExecutable(memory);
		if (executable) {
			const auto image =
				memory.Type == MEM_IMAGE
					? (DWORD64)memory.AllocationBase
					: 0;
			if (!visit(work.Rip, image, data))
				return;
		} else if (depth != 0) {
			return;
		}

		DWORD64 unwindBase = 0;
		const auto entry = executable
					   ? RtlLookupFunctionEntry(work.Rip,
								    &unwindBase,
								    nullptr)
					   : nullptr;
		if (entry) {
			PVOID handlerData = nullptr;
			DWORD64 establisher = 0;
			RtlVirtualUnwind(UNW_FLAG_NHANDLER, unwindBase,
					 work.Rip, entry, &work, &handlerData,
					 &establisher, nullptr);
		} else {
			// A Win64 leaf has no unwind entry. Also try this once
			// at the fault PC for an indirect call to invalid code.
			work.Rip = *(const DWORD64 *)sp;
			work.Rsp += sizeof(DWORD64);
		}

		if (work.Rsp <= sp)
			return;
	}
}

void SEVisitCrashFrames(const CONTEXT *context, SECrashFrameVisitor visit,
			void *data)
{
	if (!context || !visit)
		return;

	// A corrupt stack or stale unwind record must not cause another
	// exception to leave the crash reporter.
	__try {
		VisitCrashFramesImpl(*context, visit, data);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
	}
}

void SEGetCrashImageName(DWORD64 imageBase, char (&name)[MAX_PATH])
{
	name[0] = '\0';
	if (!imageBase)
		return;

	// The fault can occur during DLL attach or detach. Use the image
	// mapping rather than loading symbols or enumerating loader entries.
	wchar_t path[1024];
	const DWORD length = K32GetMappedFileNameW(
		GetCurrentProcess(), (void *)imageBase, path, ARRAYSIZE(path));
	if (!length || length >= ARRAYSIZE(path))
		return;

	path[length] = L'\0';
	const wchar_t *slash = wcsrchr(path, L'\\');
	const wchar_t *base = slash ? slash + 1 : path;
	if (!WideCharToMultiByte(CP_UTF8, 0, base, -1, name, ARRAYSIZE(name),
				 nullptr, nullptr))
		name[0] = '\0';
}

#endif // _M_AMD64
