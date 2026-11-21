// Kernel memory provider for PrismShade's manual mapper.
//
// Hyperion is a user-mode component.  The injected payload can be mapped from
// ring 0 with the four Zw memory primitives below, and its user-mode layer never
// sees a handle, a syscall or a hook on that path.  Nothing here hooks, patches
// code or creates threads: allocate, copy in, copy out, re-protect, free.

// ntifs.h is the header set that declares KAPC_STATE/KeStackAttachProcess,
// PsLookupProcessByProcessId and MmCopyVirtualMemory; ntddk.h alone leaves all
// four undefined and the file does not compile.
#include <ntifs.h>
#include <ntddk.h>
#include "psdrv.h"

static PDEVICE_OBJECT g_device = NULL;
static UNICODE_STRING g_link;

static NTSTATUS psd_lookup(ULONG pid, PEPROCESS *out)
{
   *out = NULL;
   if (pid == 0) return STATUS_INVALID_PARAMETER;
   return PsLookupProcessByProcessId(ULongToHandle(pid), out);
}

static NTSTATUS psd_alloc(PSD_REQUEST *request, uint64_t *baseOut)
{
   PEPROCESS process = NULL;
   NTSTATUS status = psd_lookup(request->pid, &process);
   if (!NT_SUCCESS(status)) return status;

   KAPC_STATE apc;
   PVOID base = NULL;
   SIZE_T size = (SIZE_T)request->size;
   KeStackAttachProcess(process, &apc);
   status = ZwAllocateVirtualMemory(ZwCurrentProcess(), &base, 0, &size,
      MEM_COMMIT | MEM_RESERVE, request->protect ? request->protect : PAGE_READWRITE);
   KeUnstackDetachProcess(&apc);

   ObDereferenceObject(process);
   if (NT_SUCCESS(status)) *baseOut = (uint64_t)(uintptr_t)base;
   return status;
}

static NTSTATUS psd_write(PSD_REQUEST *request, const UINT8 *data, SIZE_T length)
{
   if (length == 0 || length > request->size) return STATUS_INVALID_PARAMETER;
   PEPROCESS source = PsGetCurrentProcess();
   PEPROCESS target = NULL;
   NTSTATUS status = psd_lookup(request->pid, &target);
   if (!NT_SUCCESS(status)) return status;

   SIZE_T copied = 0;
   status = MmCopyVirtualMemory(source, (PVOID)data, target, (PVOID)(uintptr_t)request->address,
      length, KernelMode, &copied);
   ObDereferenceObject(target);
   return status;
}

static NTSTATUS psd_read(PSD_REQUEST *request, UINT8 *out, SIZE_T length)
{
   if (length == 0 || length > request->size) return STATUS_INVALID_PARAMETER;
   PEPROCESS source = NULL;
   PEPROCESS target = PsGetCurrentProcess();
   NTSTATUS status = psd_lookup(request->pid, &source);
   if (!NT_SUCCESS(status)) return status;

   SIZE_T copied = 0;
   status = MmCopyVirtualMemory(source, (PVOID)(uintptr_t)request->address, target, (PVOID)out,
      length, KernelMode, &copied);
   ObDereferenceObject(source);
   return status;
}

static NTSTATUS psd_protect(PSD_REQUEST *request)
{
   PEPROCESS process = NULL;
   NTSTATUS status = psd_lookup(request->pid, &process);
   if (!NT_SUCCESS(status)) return status;

   KAPC_STATE apc;
   PVOID address = (PVOID)(uintptr_t)request->address;
   SIZE_T size = (SIZE_T)request->size;
   ULONG previous = 0;
   KeStackAttachProcess(process, &apc);
   status = ZwProtectVirtualMemory(ZwCurrentProcess(), &address, &size,
      request->protect ? request->protect : PAGE_READONLY, &previous);
   KeUnstackDetachProcess(&apc);

   ObDereferenceObject(process);
   return status;
}

static NTSTATUS psd_free(PSD_REQUEST *request)
{
   PEPROCESS process = NULL;
   NTSTATUS status = psd_lookup(request->pid, &process);
   if (!NT_SUCCESS(status)) return status;

   KAPC_STATE apc;
   PVOID address = (PVOID)(uintptr_t)request->address;
   SIZE_T size = 0;
   KeStackAttachProcess(process, &apc);
   status = ZwFreeVirtualMemory(ZwCurrentProcess(), &address, &size, MEM_RELEASE);
   KeUnstackDetachProcess(&apc);

   ObDereferenceObject(process);
   return status;
}

static NTSTATUS psd_dispatch_ioctl(PDEVICE_OBJECT device, PIRP irp)
{
// The device takes a pid and an address from user mode.  Without a caller gate
// it is a loadable read/write primitive for anything that can open it.
static BOOLEAN psd_caller_is_elevated(void)
{
   SECURITY_SUBJECT_CONTEXT subject = {0};
   SeCaptureSubjectContext(&subject);
   const BOOLEAN elevated = SeTokenIsAdmin(SeQuerySubjectContextToken(&subject));
   SeReleaseSubjectContext(&subject);
   return elevated;
}

static NTSTATUS psd_dispatch_ioctl(PDEVICE_OBJECT device, PIRP irp)
{
   UNREFERENCED_PARAMETER(device);
   PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(irp);
   const ULONG code = stack->Parameters.DeviceIoControl.IoControlCode;
   const ULONG inLength = stack->Parameters.DeviceIoControl.InputBufferLength;
   const ULONG outLength = stack->Parameters.DeviceIoControl.OutputBufferLength;
   void *buffer = irp->AssociatedIrp.SystemBuffer;

   NTSTATUS status = STATUS_INVALID_PARAMETER;
   ULONG information = 0;

   // Every request is a cross-process read/write primitive keyed by pid.  Only
   // an elevated caller is served; an unprivileged process opening the device
   // gets nothing.
   if (!psd_caller_is_elevated()) {
      status = STATUS_ACCESS_DENIED;
   } else if (buffer != NULL && inLength >= sizeof(PSD_REQUEST)) {
      PSD_REQUEST *request = (PSD_REQUEST *)buffer;
      const ULONG payloadIn = inLength - (ULONG)sizeof(PSD_REQUEST);
      const ULONG payloadOut = outLength > (ULONG)sizeof(PSD_REQUEST)
         ? outLength - (ULONG)sizeof(PSD_REQUEST) : 0;
      UINT8 *payload = (UINT8 *)buffer + sizeof(PSD_REQUEST);

      switch (code) {
      case IOCTL_PSD_PING:
         status = STATUS_SUCCESS;
         break;
      case IOCTL_PSD_ALLOC: {
         PSD_RESPONSE *response = (PSD_RESPONSE *)buffer;
         uint64_t base = 0;
         status = psd_alloc(request, &base);
         response->status = status;
         response->address = base;
         information = (ULONG)sizeof(PSD_RESPONSE);
         break;
      }
      case IOCTL_PSD_WRITE:
         status = psd_write(request, payload, payloadIn);
         break;
      case IOCTL_PSD_READ:
         {
            // Report what was actually written back, not the size asked for:
            // the tail of a short read would otherwise be returned as data.
            const ULONG copied = payloadOut < request->size ? payloadOut : (ULONG)request->size;
            status = psd_read(request, payload, copied);
            if (NT_SUCCESS(status)) information = (ULONG)sizeof(PSD_REQUEST) + copied;
         }
         break;
      case IOCTL_PSD_PROTECT:
         status = psd_protect(request);
         break;
      case IOCTL_PSD_FREE:
         status = psd_free(request);
         break;
      default:
         status = STATUS_INVALID_DEVICE_REQUEST;
         break;
      }
   }

   irp->IoStatus.Status = status;
   irp->IoStatus.Information = information;
   IoCompleteRequest(irp, IO_NO_INCREMENT);
   return status;
}

static NTSTATUS psd_create(PDEVICE_OBJECT device, PIRP irp)
{
   UNREFERENCED_PARAMETER(device);
   irp->IoStatus.Status = STATUS_SUCCESS;
   irp->IoStatus.Information = 0;
   IoCompleteRequest(irp, IO_NO_INCREMENT);
   return STATUS_SUCCESS;
}

static VOID psd_unload(PDRIVER_OBJECT driver)
{
   UNICODE_STRING name;
   RtlInitUnicodeString(&name, PSD_LINK_NAME);
   IoDeleteSymbolicLink(&name);
   if (g_device != NULL) IoDeleteDevice(g_device);
   g_device = NULL;
   UNREFERENCED_PARAMETER(driver);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING registryPath)
{
   UNREFERENCED_PARAMETER(registryPath);
   UNICODE_STRING deviceName;
   RtlInitUnicodeString(&deviceName, PSD_DEVICE_NAME);
   RtlInitUnicodeString(&g_link, PSD_LINK_NAME);

   NTSTATUS status = IoCreateDevice(driver, 0, &deviceName, FILE_DEVICE_UNKNOWN,
      FILE_DEVICE_SECURE_OPEN, FALSE, &g_device);
   if (!NT_SUCCESS(status)) return status;

   status = IoCreateSymbolicLink(&g_link, &deviceName);
   if (!NT_SUCCESS(status)) {
      IoDeleteDevice(g_device);
      g_device = NULL;
      return status;
   }

   driver->MajorFunction[IRP_MJ_CREATE] = psd_create;
   driver->MajorFunction[IRP_MJ_CLOSE] = psd_create;
   driver->MajorFunction[IRP_MJ_DEVICE_CONTROL] = psd_dispatch_ioctl;
   driver->DriverUnload = psd_unload;
   return STATUS_SUCCESS;
}
