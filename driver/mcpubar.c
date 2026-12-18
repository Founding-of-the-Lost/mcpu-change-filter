/* mcpubar.sys - minimal WDM function driver for the MCPU PCIe endpoint.
 *
 * Exposes exactly one thing: aligned 32-bit reads/writes inside the device's
 * own BAR0 (4 KiB), via \\.\McpuBar0 and buffered IOCTLs.  No DMA, no
 * interrupts, no access to any other physical address.
 *
 * v35: IOCTL_MCPU_READWIDE reads with 8/16/32-byte CPU loads (one PCIe read
 * request per load) inside BAR0 0x600-0xFFF only (side-effect-free list/data
 * windows), and only when the card reports multi-DWORD read support
 * (SCN1 magic at 0x400 and bit 1 of 0x404, both read with 32-bit loads).
 * Older images answer multi-DWORD reads with an error completion, so the
 * check runs before every wide read.
 *
 * v36 (DMA): if the card reports DMA support (0x404 bit 2), the driver gets a
 * DMA adapter (32-bit, bus master) and one common buffer of DMA_BYTES, enables
 * bus mastering, and arms the card's fence with that buffer's bus address and
 * size. The card can only write inside that buffer (fenced in hardware), and
 * user mode can never change where: BAR writes to 0x440-0x44F are refused.
 * Teardown always disarms the card and waits for it to go idle before the
 * buffer is freed. User mode reads the buffer by copy (DMA_COPY / DMA_DIRTY);
 * nothing is mapped into user address space.
 *
 * v38 (SCN2, 1 GB image): magic "SCN2" at 0x400. The DMA target is a ring of
 * 2^log2 bytes plus 4 KiB (the card's status word {ops, wp} sits at ring end).
 * The driver allocates the largest ring it can get (4 MiB down to 64 KiB),
 * programs 0x440 base / 0x444 log2 / 0x448 enable and verifies them; user mode
 * still cannot write 0x440-0x44F, but may write 0x450 (ring read pointer:
 * flow control only - the card's fences do not depend on it). Disarm writes 0
 * to 0x448 until the card confirms, and waits for the sys-side fence to report
 * quiet (0x4FC bit 31, a local register that never waits on the DDR clock).
 * The mailbox also closes the sys-side fence directly on any disarm write, so
 * this holds even if the DDR clock domain has stopped answering.
 */
#include <ntddk.h>

#define MCPU_BAR_BYTES 4096u
#define FILE_DEVICE_MCPU 0x8337
#define IOCTL_MCPU_READ32  ((ULONG)CTL_CODE(FILE_DEVICE_MCPU, 0x800, METHOD_BUFFERED, FILE_READ_DATA))
#define IOCTL_MCPU_WRITE32 ((ULONG)CTL_CODE(FILE_DEVICE_MCPU, 0x801, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA))
#define IOCTL_MCPU_INFO    ((ULONG)CTL_CODE(FILE_DEVICE_MCPU, 0x802, METHOD_BUFFERED, FILE_READ_DATA))
#define IOCTL_MCPU_READWIDE ((ULONG)CTL_CODE(FILE_DEVICE_MCPU, 0x803, METHOD_BUFFERED, FILE_READ_DATA))
#define MCPU_POOL_TAG      0x7570634Du /* 'Mcpu' */
#define MAX_WORDS 1024u
#define WIDE_MIN_OFFSET 0x600u
#define SCN1_MAGIC 0x314e4353u
#define SCN2_MAGIC 0x324e4353u
#define SCN2_RING_LOG2_MAX 22u     /* 4 MiB ring (+4 KiB status) */
#define SCN2_RING_LOG2_MIN 16u     /* 64 KiB */
#define MCPU_XS_LEGACY 0x3ull  /* XSTATE_MASK_LEGACY (x87 + SSE) */
#define MCPU_XS_AVX    0x4ull  /* XSTATE_MASK_AVX */

typedef struct { ULONG Offset; ULONG Count; } MCPU_READ_REQ;            /* out: Count ULONGs */
typedef struct { ULONG Offset; ULONG Count; ULONG Width; } MCPU_READWIDE_REQ; /* Width 4/8/16/32 bytes */
typedef struct { ULONG Offset; ULONG Count; ULONG Data[1]; } MCPU_WRITE_REQ;
typedef struct { ULONGLONG PhysBase; ULONG Length; ULONG Mapped; } MCPU_INFO;

#define IOCTL_MCPU_DMA_INFO  ((ULONG)CTL_CODE(FILE_DEVICE_MCPU, 0x804, METHOD_BUFFERED, FILE_READ_DATA))
#define IOCTL_MCPU_DMA_COPY  ((ULONG)CTL_CODE(FILE_DEVICE_MCPU, 0x805, METHOD_OUT_DIRECT, FILE_READ_DATA))
#define IOCTL_MCPU_DMA_DIRTY ((ULONG)CTL_CODE(FILE_DEVICE_MCPU, 0x806, METHOD_OUT_DIRECT, FILE_READ_DATA))
#define DMA_BYTES      0x45000u   /* 256 KiB image + 16 KiB list + 4 KiB (sequence word at 0x44000) */
#define DMA_LIST_OFF   0x40000u
#define DMA_CFG_LO     0x440u     /* BAR range user mode may not write: DMA base/size/control */
#define DMA_CFG_HI     0x450u
typedef struct { ULONGLONG Bus; ULONG Size; ULONG Armed; ULONG CardStatus; ULONG CardOps; ULONG Swap; ULONG SetupStatus; } MCPU_DMA_INFO;
typedef struct { ULONG Offset; ULONG Length; } MCPU_DMA_COPY_REQ;       /* out: Length bytes */
typedef struct { ULONG Count; } MCPU_DMA_DIRTY_REQ;                     /* out: Count*4 list + Count*64 lines */

typedef struct {
    PDEVICE_OBJECT Self;
    PDEVICE_OBJECT Lower;
    PDEVICE_OBJECT Pdo;
    volatile ULONG *Bar;
    PHYSICAL_ADDRESS BarPhys;
    ULONG BarLen;
    BOOLEAN LinkMade;
    BOOLEAN Removed;
    IO_REMOVE_LOCK RemoveLock;
    FAST_MUTEX Lock;
    /* v36 DMA */
    PDMA_ADAPTER Dma;
    PVOID DmaVa;
    PHYSICAL_ADDRESS DmaBus;
    BOOLEAN DmaArmed;
    BOOLEAN Swap;          /* BAR words arrive byte-reversed */
    NTSTATUS DmaSetup;     /* why DMA is (not) available, for DMA_INFO */
    NTSTATUS DmaQuery;     /* BUS_INTERFACE_STANDARD query result (diagnostic, DMA_INFO word 6) */
    BOOLEAN Scn2;          /* v38 card */
    ULONG DmaBytes;        /* size of the common buffer (SCN1: DMA_BYTES; SCN2: ring + 4 KiB) */
} DEV_EXT;

static UNICODE_STRING g_DevName, g_LinkName;
static LONG g_Instances = 0;

DRIVER_INITIALIZE DriverEntry;

static NTSTATUS complete(PIRP irp, NTSTATUS st, ULONG_PTR info)
{
    irp->IoStatus.Status = st;
    irp->IoStatus.Information = info;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return st;
}

static NTSTATUS sync_done(PDEVICE_OBJECT d, PIRP irp, PVOID ctx)
{
    UNREFERENCED_PARAMETER(d); UNREFERENCED_PARAMETER(irp);
    KeSetEvent((PKEVENT)ctx, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static NTSTATUS forward_sync(DEV_EXT *x, PIRP irp)
{
    KEVENT ev;
    KeInitializeEvent(&ev, NotificationEvent, FALSE);
    IoCopyCurrentIrpStackLocationToNext(irp);
    IoSetCompletionRoutine(irp, sync_done, &ev, TRUE, TRUE, TRUE);
    NTSTATUS st = IoCallDriver(x->Lower, irp);
    if (st == STATUS_PENDING) {
        KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, NULL);
        st = irp->IoStatus.Status;
    }
    return st;
}

static ULONG bswap32(ULONG v);

static ULONG bar_rd(volatile ULONG *bar, BOOLEAN swap, ULONG off)
{
    ULONG v = READ_REGISTER_ULONG((PULONG)(bar + off / 4u));
    return swap ? bswap32(v) : v;
}

static void bar_wr(volatile ULONG *bar, BOOLEAN swap, ULONG off, ULONG v)
{
    WRITE_REGISTER_ULONG((PULONG)(bar + off / 4u), swap ? bswap32(v) : v);
}

/* Disarm the card and wait (bounded) for it to go idle: no new burst starts after the disarm,
 * an open one finishes within microseconds. Safe to call with DMA never armed. */
static void card_disarm(volatile ULONG *bar, BOOLEAN swap, BOOLEAN scn2)
{
    if (scn2) {
        /* The first disarm write closes the sys-side fence at once (no new burst can start). Repeat it until
         * SCN2 itself reads disarmed (a dead DDR clock answers 0xffffffff after the 25 us watchdog), and wait
         * for the fence to be quiet (no burst in flight). Bounded: <= ~200 ms. */
        for (ULONG i = 0; i < 2000u; i++) {
            bar_wr(bar, swap, 0x448u, 0);
            ULONG q = bar_rd(bar, swap, 0x4fcu);
            ULONG e = bar_rd(bar, swap, 0x448u);
            if (q == 0xffffffffu)                    /* card gone */
                break;
            if ((q >> 31) && e == 0)
                break;
            KeStallExecutionProcessor(50);
        }
        return;
    }
    bar_wr(bar, swap, 0x448u, 0);
    for (ULONG i = 0; i < 2000u; i++) {          /* <= ~100 ms */
        ULONG s = bar_rd(bar, swap, 0x404u);
        if (s == 0xffffffffu || (s & 1u) == 0)   /* gone, or idle */
            break;
        KeStallExecutionProcessor(50);
    }
    (void)bar_rd(bar, swap, 0x448u);             /* flush the posted disarm */
}

/* {496B8281-6F25-11D0-BEAF-08002BE2092F} */
static const GUID MCPU_GUID_BUS_INTERFACE_STANDARD =
    { 0x496b8281, 0x6f25, 0x11d0, { 0xbe, 0xaf, 0x08, 0x00, 0x2b, 0xe2, 0x09, 0x2f } };

/* Synchronous config-space read/write through the PCI bus driver (PASSIVE_LEVEL). */
static NTSTATUS pci_config(DEV_EXT *x, BOOLEAN write, PVOID buf, ULONG off, ULONG len)
{
    KEVENT ev;
    IO_STATUS_BLOCK iosb;
    KeInitializeEvent(&ev, NotificationEvent, FALSE);
    PIRP irp = IoBuildSynchronousFsdRequest(IRP_MJ_PNP, x->Lower, NULL, 0, NULL, &ev, &iosb);
    if (!irp)
        return STATUS_INSUFFICIENT_RESOURCES;
    irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    PIO_STACK_LOCATION s = IoGetNextIrpStackLocation(irp);
    s->MinorFunction = write ? IRP_MN_WRITE_CONFIG : IRP_MN_READ_CONFIG;
    s->Parameters.ReadWriteConfig.WhichSpace = PCI_WHICHSPACE_CONFIG;
    s->Parameters.ReadWriteConfig.Buffer = buf;
    s->Parameters.ReadWriteConfig.Offset = off;
    s->Parameters.ReadWriteConfig.Length = len;
    NTSTATUS st = IoCallDriver(x->Lower, irp);
    if (st == STATUS_PENDING) {
        KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, NULL);
        st = iosb.Status;
    }
    return st;
}

/* Turn on Bus Master Enable in the PCI command register if the PCI driver left it off. */
static NTSTATUS enable_bus_master(DEV_EXT *x)
{
    BUS_INTERFACE_STANDARD bi;
    KEVENT ev;
    IO_STATUS_BLOCK iosb;
    RtlZeroMemory(&bi, sizeof(bi));
    KeInitializeEvent(&ev, NotificationEvent, FALSE);
    PIRP irp = IoBuildSynchronousFsdRequest(IRP_MJ_PNP, x->Lower, NULL, 0, NULL, &ev, &iosb);
    if (!irp)
        return STATUS_INSUFFICIENT_RESOURCES;
    irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    PIO_STACK_LOCATION s = IoGetNextIrpStackLocation(irp);
    s->MinorFunction = IRP_MN_QUERY_INTERFACE;
    s->Parameters.QueryInterface.InterfaceType = (LPGUID)&MCPU_GUID_BUS_INTERFACE_STANDARD;
    s->Parameters.QueryInterface.Size = sizeof(bi);
    s->Parameters.QueryInterface.Version = 1;
    s->Parameters.QueryInterface.Interface = (PINTERFACE)&bi;
    s->Parameters.QueryInterface.InterfaceSpecificData = NULL;
    NTSTATUS st = IoCallDriver(x->Lower, irp);
    if (st == STATUS_PENDING) {
        KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, NULL);
        st = iosb.Status;
    }
    x->DmaQuery = st;
    if (!NT_SUCCESS(st)) {
        /* Fallback: IRP_MN_READ_CONFIG / IRP_MN_WRITE_CONFIG to the PCI PDO. */
        USHORT c = 0;
        st = pci_config(x, FALSE, &c, 4, sizeof(c));
        if (NT_SUCCESS(st) && (c & PCI_ENABLE_BUS_MASTER) == 0) {
            c |= PCI_ENABLE_BUS_MASTER;
            st = pci_config(x, TRUE, &c, 4, sizeof(c));
        }
        return st;
    }
    USHORT cmd = 0;
    if (bi.GetBusData(bi.Context, PCI_WHICHSPACE_CONFIG, &cmd, 4, sizeof(cmd)) != sizeof(cmd)) {
        st = STATUS_DEVICE_CONFIGURATION_ERROR;
    } else if ((cmd & PCI_ENABLE_BUS_MASTER) == 0) {
        cmd |= PCI_ENABLE_BUS_MASTER;
        if (bi.SetBusData(bi.Context, PCI_WHICHSPACE_CONFIG, &cmd, 4, sizeof(cmd)) != sizeof(cmd))
            st = STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    bi.InterfaceDereference(bi.Context);
    return st;
}

/* Runs at PASSIVE_LEVEL in START_DEVICE, before the BAR is published to IOCTLs. */
static NTSTATUS dma_setup2(DEV_EXT *x, volatile ULONG *bar, BOOLEAN swap)
{
    card_disarm(bar, swap, TRUE);                    /* never trust a previous arming */
    if ((bar_rd(bar, swap, 0x4fcu) >> 31) == 0 || bar_rd(bar, swap, 0x448u) != 0)
        return STATUS_DEVICE_NOT_READY;              /* could not confirm disarmed: no buffer, no bus master */
    DEVICE_DESCRIPTION dd;
    RtlZeroMemory(&dd, sizeof(dd));
    dd.Version = DEVICE_DESCRIPTION_VERSION2;
    dd.Master = TRUE;
    dd.ScatterGather = FALSE;
    dd.Dma32BitAddresses = TRUE;                     /* card issues 32-bit addresses only */
    dd.Dma64BitAddresses = FALSE;
    dd.InterfaceType = PCIBus;
    dd.MaximumLength = (1u << SCN2_RING_LOG2_MAX) + 4096u;
    ULONG nmaps = 0;
    PDMA_ADAPTER a = IoGetDmaAdapter(x->Pdo, &dd, &nmaps);
    if (!a)
        return STATUS_INSUFFICIENT_RESOURCES;
    PHYSICAL_ADDRESS bus;
    PVOID va = NULL;
    ULONG lg = SCN2_RING_LOG2_MAX, bytes = 0;
    for (; lg >= SCN2_RING_LOG2_MIN; lg--) {
        bytes = (1u << lg) + 4096u;
        bus.QuadPart = 0;
        va = a->DmaOperations->AllocateCommonBuffer(a, bytes, &bus, TRUE);
        if (!va)
            continue;
        if (bus.HighPart == 0 && (bus.LowPart & 0xfffu) == 0 && (ULONGLONG)bus.LowPart + bytes <= 0x100000000ull)
            break;
        a->DmaOperations->FreeCommonBuffer(a, bytes, bus, va, TRUE);
        va = NULL;
    }
    if (!va) {
        a->DmaOperations->PutDmaAdapter(a);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(va, bytes);
    x->Dma = a;
    x->DmaVa = va;
    x->DmaBus = bus;
    x->DmaBytes = bytes;
    NTSTATUS st = enable_bus_master(x);
    if (!NT_SUCCESS(st) && (bar_rd(bar, swap, 0x44cu) & 2u) == 0)
        return st;                                   /* buffer kept; freed at teardown; card stays disarmed */
    bar_wr(bar, swap, 0x440u, bus.LowPart);
    bar_wr(bar, swap, 0x444u, lg);
    bar_wr(bar, swap, 0x448u, 1);
    if (bar_rd(bar, swap, 0x448u) != 1u || bar_rd(bar, swap, 0x440u) != bus.LowPart ||
        bar_rd(bar, swap, 0x444u) != lg) {
        card_disarm(bar, swap, TRUE);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    x->DmaArmed = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS dma_setup(DEV_EXT *x, volatile ULONG *bar, BOOLEAN swap)
{
    if ((bar_rd(bar, swap, 0x404u) & 4u) == 0)
        return STATUS_NOT_SUPPORTED;                 /* image without DMA: nothing to do */
    card_disarm(bar, swap, FALSE);                   /* never trust a previous arming */
    DEVICE_DESCRIPTION dd;
    RtlZeroMemory(&dd, sizeof(dd));
    dd.Version = DEVICE_DESCRIPTION_VERSION2;
    dd.Master = TRUE;
    dd.ScatterGather = FALSE;
    dd.Dma32BitAddresses = TRUE;                     /* card issues 32-bit addresses only */
    dd.Dma64BitAddresses = FALSE;
    dd.InterfaceType = PCIBus;
    dd.MaximumLength = DMA_BYTES;
    ULONG nmaps = 0;
    PDMA_ADAPTER a = IoGetDmaAdapter(x->Pdo, &dd, &nmaps);
    if (!a)
        return STATUS_INSUFFICIENT_RESOURCES;
    PHYSICAL_ADDRESS bus;
    bus.QuadPart = 0;
    PVOID va = a->DmaOperations->AllocateCommonBuffer(a, DMA_BYTES, &bus, TRUE);
    if (!va) {
        a->DmaOperations->PutDmaAdapter(a);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    if (bus.HighPart != 0 || (bus.LowPart & 0xfffu) != 0 || (ULONGLONG)bus.LowPart + DMA_BYTES > 0x100000000ull) {
        a->DmaOperations->FreeCommonBuffer(a, DMA_BYTES, bus, va, TRUE);
        a->DmaOperations->PutDmaAdapter(a);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    RtlZeroMemory(va, DMA_BYTES);
    x->DmaBytes = DMA_BYTES;
    x->Dma = a;
    x->DmaVa = va;
    x->DmaBus = bus;
    NTSTATUS st = enable_bus_master(x);
    if (!NT_SUCCESS(st) && (bar_rd(bar, swap, 0x44cu) & 4u) == 0)
        return st;                                   /* buffer kept; freed at teardown; card stays disarmed */
    /* (if both PCI routes failed but the card itself sees Bus Master Enable, pci.sys already set it) */
    bar_wr(bar, swap, 0x440u, bus.LowPart);
    bar_wr(bar, swap, 0x444u, DMA_BYTES);
    bar_wr(bar, swap, 0x448u, 1);
    if (bar_rd(bar, swap, 0x448u) != 1u || bar_rd(bar, swap, 0x440u) != bus.LowPart ||
        bar_rd(bar, swap, 0x444u) != DMA_BYTES) {
        card_disarm(bar, swap, FALSE);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    x->DmaArmed = TRUE;
    return STATUS_SUCCESS;
}

/* Disarm the card, wait for idle, then free the buffer. Must be called while the BAR is still mapped. */
static void dma_teardown(DEV_EXT *x, BOOLEAN card_present)
{
    ExAcquireFastMutex(&x->Lock);
    PDMA_ADAPTER a = x->Dma;
    PVOID va = x->DmaVa;
    PHYSICAL_ADDRESS bus = x->DmaBus;
    volatile ULONG *bar = x->Bar;
    BOOLEAN swap = x->Swap, scn2 = x->Scn2;
    ULONG bytes = x->DmaBytes;
    x->DmaVa = NULL;                 /* IOCTLs hold the lock while copying; none can start now */
    x->DmaArmed = FALSE;
    x->Dma = NULL;
    ExReleaseFastMutex(&x->Lock);
    if (bar && card_present)
        card_disarm(bar, swap, scn2);
    if (a) {
        if (va)
            a->DmaOperations->FreeCommonBuffer(a, bytes, bus, va, TRUE);
        a->DmaOperations->PutDmaAdapter(a);
    }
}

static void unmap_bar(DEV_EXT *x)
{
    ExAcquireFastMutex(&x->Lock);
    if (x->Bar) {
        MmUnmapIoSpace((PVOID)x->Bar, x->BarLen);
        x->Bar = NULL;
    }
    ExReleaseFastMutex(&x->Lock);
}

static NTSTATUS start_device(DEV_EXT *x, PIRP irp)
{
    PIO_STACK_LOCATION s = IoGetCurrentIrpStackLocation(irp);
    PCM_RESOURCE_LIST tr = s->Parameters.StartDevice.AllocatedResourcesTranslated;
    if (!tr || tr->Count < 1)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    PCM_PARTIAL_RESOURCE_LIST pl = &tr->List[0].PartialResourceList;
    for (ULONG i = 0; i < pl->Count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &pl->PartialDescriptors[i];
        if (d->Type == CmResourceTypeMemory && d->u.Memory.Length == MCPU_BAR_BYTES) {
            PVOID va = MmMapIoSpace(d->u.Memory.Start, MCPU_BAR_BYTES, MmNonCached);
            if (!va)
                return STATUS_INSUFFICIENT_RESOURCES;
            volatile ULONG *bar = (volatile ULONG *)va;
            ULONG m = READ_REGISTER_ULONG((PULONG)(bar + 0x400u / 4u));
            BOOLEAN swap = (m == bswap32(SCN1_MAGIC) || m == bswap32(SCN2_MAGIC));
            x->Swap = swap;
            x->Scn2 = (m == SCN2_MAGIC || m == bswap32(SCN2_MAGIC));
            if (x->Scn2)
                x->DmaSetup = dma_setup2(x, bar, swap);
            else
                x->DmaSetup = (swap || m == SCN1_MAGIC) ? dma_setup(x, bar, swap) : STATUS_NOT_SUPPORTED;
            ExAcquireFastMutex(&x->Lock);
            x->Bar = (volatile ULONG *)va;
            x->BarPhys = d->u.Memory.Start;
            x->BarLen = MCPU_BAR_BYTES;
            ExReleaseFastMutex(&x->Lock);
            return STATUS_SUCCESS;
        }
    }
    return STATUS_DEVICE_CONFIGURATION_ERROR;
}

static NTSTATUS dispatch_pnp(PDEVICE_OBJECT dev, PIRP irp)
{
    DEV_EXT *x = (DEV_EXT *)dev->DeviceExtension;
    PIO_STACK_LOCATION s = IoGetCurrentIrpStackLocation(irp);
    NTSTATUS st = IoAcquireRemoveLock(&x->RemoveLock, irp);
    if (!NT_SUCCESS(st))
        return complete(irp, st, 0);

    switch (s->MinorFunction) {
    case IRP_MN_START_DEVICE:
        st = forward_sync(x, irp);
        if (NT_SUCCESS(st))
            st = start_device(x, irp);
        complete(irp, st, 0);
        IoReleaseRemoveLock(&x->RemoveLock, irp);
        return st;

    case IRP_MN_QUERY_STOP_DEVICE:
    case IRP_MN_QUERY_REMOVE_DEVICE:
    case IRP_MN_CANCEL_STOP_DEVICE:
    case IRP_MN_CANCEL_REMOVE_DEVICE:
        irp->IoStatus.Status = STATUS_SUCCESS;
        break;

    case IRP_MN_STOP_DEVICE:
    case IRP_MN_SURPRISE_REMOVAL:
        dma_teardown(x, s->MinorFunction == IRP_MN_STOP_DEVICE);
        unmap_bar(x);
        irp->IoStatus.Status = STATUS_SUCCESS;
        break;

    case IRP_MN_REMOVE_DEVICE:
        x->Removed = TRUE;
        IoReleaseRemoveLockAndWait(&x->RemoveLock, irp);
        dma_teardown(x, TRUE);
        unmap_bar(x);
        if (x->LinkMade)
            IoDeleteSymbolicLink(&g_LinkName);
        irp->IoStatus.Status = STATUS_SUCCESS;
        IoSkipCurrentIrpStackLocation(irp);
        st = IoCallDriver(x->Lower, irp);
        IoDetachDevice(x->Lower);
        IoDeleteDevice(dev);
        InterlockedDecrement(&g_Instances);
        return st;
    default:
        break;
    }
    IoSkipCurrentIrpStackLocation(irp);
    st = IoCallDriver(x->Lower, irp);
    IoReleaseRemoveLock(&x->RemoveLock, irp);
    return st;
}

static NTSTATUS dispatch_power(PDEVICE_OBJECT dev, PIRP irp)
{
    DEV_EXT *x = (DEV_EXT *)dev->DeviceExtension;
    PoStartNextPowerIrp(irp);
    IoSkipCurrentIrpStackLocation(irp);
    return PoCallDriver(x->Lower, irp);
}

static NTSTATUS dispatch_passthru(PDEVICE_OBJECT dev, PIRP irp)
{
    DEV_EXT *x = (DEV_EXT *)dev->DeviceExtension;
    IoSkipCurrentIrpStackLocation(irp);
    return IoCallDriver(x->Lower, irp);
}

static NTSTATUS dispatch_create_close(PDEVICE_OBJECT dev, PIRP irp)
{
    DEV_EXT *x = (DEV_EXT *)dev->DeviceExtension;
    if (IoGetCurrentIrpStackLocation(irp)->MajorFunction == IRP_MJ_CREATE && (x->Removed || !x->Bar))
        return complete(irp, STATUS_DEVICE_NOT_READY, 0);
    return complete(irp, STATUS_SUCCESS, 0);
}

static BOOLEAN range_ok(ULONG off, ULONG count)
{
    if (off & 3u || count == 0 || count > MAX_WORDS)
        return FALSE;
    if (off >= MCPU_BAR_BYTES)
        return FALSE;
    return (ULONGLONG)off + (ULONGLONG)count * 4u <= MCPU_BAR_BYTES;
}

static ULONG bswap32(ULONG v)
{
    return (v >> 24) | ((v >> 8) & 0xff00u) | ((v << 8) & 0xff0000u) | (v << 24);
}

/* Card must say SCN1 + multi-DWORD capable, using only single-DWORD reads. */
static BOOLEAN wide_capable(DEV_EXT *x)
{
    ULONG m = READ_REGISTER_ULONG((PULONG)(x->Bar + 0x400u / 4u));
    ULONG p = READ_REGISTER_ULONG((PULONG)(x->Bar + 0x404u / 4u));
    if (m == bswap32(SCN1_MAGIC))
        p = bswap32(p);
    else if (m != SCN1_MAGIC)
        return FALSE;
    return (p >> 16) == 0x1004u && (p & 2u) != 0;
}

static NTSTATUS read_wide(DEV_EXT *x, ULONG off, ULONG count, ULONG width, ULONG *out)
{
    volatile UCHAR *src = (volatile UCHAR *)x->Bar + off;
    UCHAR *dst = (UCHAR *)out;
    ULONG bytes = count * 4u;
    if (width == 4u) {
        for (ULONG k = 0; k < count; k++)
            out[k] = READ_REGISTER_ULONG((PULONG)(src + 4u * k));
        return STATUS_SUCCESS;
    }
    if (width == 8u) {
        for (ULONG b = 0; b < bytes; b += 8u) {
            ULONG64 v;
            __asm__ __volatile__("movq (%1), %0" : "=r"(v) : "r"(src + b) : "memory");
            *(ULONG64 *)(dst + b) = v;
        }
        return STATUS_SUCCESS;
    }
    if (width == 32u && (RtlGetEnabledExtendedFeatures(MCPU_XS_AVX) & MCPU_XS_AVX) == 0)
        return STATUS_NOT_SUPPORTED;
    XSTATE_SAVE save;
    NTSTATUS st = KeSaveExtendedProcessorState(MCPU_XS_LEGACY | MCPU_XS_AVX, &save);
    if (!NT_SUCCESS(st))
        return st;
    if (width == 16u) {
        for (ULONG b = 0; b < bytes; b += 16u)
            __asm__ __volatile__("movdqa (%1), %%xmm0\n\tmovdqu %%xmm0, (%0)"
                                 : : "r"(dst + b), "r"(src + b) : "xmm0", "memory");
    } else {
        for (ULONG b = 0; b < bytes; b += 32u)
            __asm__ __volatile__("vmovdqa (%1), %%ymm0\n\tvmovdqu %%ymm0, (%0)"
                                 : : "r"(dst + b), "r"(src + b) : "xmm0", "memory");
        __asm__ __volatile__("vzeroupper" ::: "memory");
    }
    KeRestoreExtendedProcessorState(&save);
    return STATUS_SUCCESS;
}

static NTSTATUS dispatch_ioctl(PDEVICE_OBJECT dev, PIRP irp)
{
    DEV_EXT *x = (DEV_EXT *)dev->DeviceExtension;
    PIO_STACK_LOCATION s = IoGetCurrentIrpStackLocation(irp);
    ULONG code = s->Parameters.DeviceIoControl.IoControlCode;
    ULONG inLen = s->Parameters.DeviceIoControl.InputBufferLength;
    ULONG outLen = s->Parameters.DeviceIoControl.OutputBufferLength;
    PVOID buf = irp->AssociatedIrp.SystemBuffer;
    NTSTATUS st = IoAcquireRemoveLock(&x->RemoveLock, irp);
    ULONG_PTR info = 0;
    if (!NT_SUCCESS(st))
        return complete(irp, st, 0);

    ExAcquireFastMutex(&x->Lock);
    if (!x->Bar) {
        st = STATUS_DEVICE_NOT_READY;
    } else if (code == IOCTL_MCPU_INFO) {
        if (outLen < sizeof(MCPU_INFO)) {
            st = STATUS_BUFFER_TOO_SMALL;
        } else {
            MCPU_INFO *i = (MCPU_INFO *)buf;
            i->PhysBase = (ULONGLONG)x->BarPhys.QuadPart;
            i->Length = x->BarLen;
            i->Mapped = 1;
            info = sizeof(MCPU_INFO);
            st = STATUS_SUCCESS;
        }
    } else if (code == IOCTL_MCPU_READ32) {
        MCPU_READ_REQ r;
        if (inLen < sizeof(r)) {
            st = STATUS_INVALID_PARAMETER;
        } else {
            RtlCopyMemory(&r, buf, sizeof(r));
            if (!range_ok(r.Offset, r.Count) || outLen < r.Count * 4u) {
                st = STATUS_INVALID_PARAMETER;
            } else {
                ULONG *out = (ULONG *)buf;
                for (ULONG k = 0; k < r.Count; k++)
                    out[k] = READ_REGISTER_ULONG((PULONG)(x->Bar + (r.Offset / 4u) + k));
                info = r.Count * 4u;
                st = STATUS_SUCCESS;
            }
        }
    } else if (code == IOCTL_MCPU_READWIDE) {
        MCPU_READWIDE_REQ r;
        if (inLen < sizeof(r)) {
            st = STATUS_INVALID_PARAMETER;
        } else {
            RtlCopyMemory(&r, buf, sizeof(r));
            if (!range_ok(r.Offset, r.Count) || outLen < r.Count * 4u || r.Offset < WIDE_MIN_OFFSET ||
                !(r.Width == 4u || r.Width == 8u || r.Width == 16u || r.Width == 32u) ||
                (r.Offset % r.Width) != 0 || ((r.Count * 4u) % r.Width) != 0) {
                st = STATUS_INVALID_PARAMETER;
            } else if (r.Width > 4u && !wide_capable(x)) {
                st = STATUS_NOT_SUPPORTED;
            } else {
                st = read_wide(x, r.Offset, r.Count, r.Width, (ULONG *)buf);
                if (NT_SUCCESS(st))
                    info = r.Count * 4u;
            }
        }
    } else if (code == IOCTL_MCPU_DMA_INFO) {
        if (outLen < sizeof(MCPU_DMA_INFO)) {
            st = STATUS_BUFFER_TOO_SMALL;
        } else {
            MCPU_DMA_INFO *i = (MCPU_DMA_INFO *)buf;
            RtlZeroMemory(i, sizeof(*i));
            i->Bus = (ULONGLONG)x->DmaBus.QuadPart;
            i->Size = x->DmaVa ? x->DmaBytes : 0;   /* SCN2: ring = Size - 4096 */
            i->Armed = x->DmaArmed ? 1u : 0u;
            i->Swap = (ULONG)x->DmaQuery;    /* word 6: interface query status (host does not use swap) */
            i->SetupStatus = (ULONG)x->DmaSetup;
            if (x->Scn2) {
                i->CardStatus = bar_rd(x->Bar, x->Swap, 0x44cu);   /* {viol, 14'd0, bme, en} */
                i->CardOps = bar_rd(x->Bar, x->Swap, 0x458u);      /* ring ops */
            } else if (bar_rd(x->Bar, x->Swap, 0x404u) & 4u) {
                i->CardStatus = bar_rd(x->Bar, x->Swap, 0x44cu);
                i->CardOps = bar_rd(x->Bar, x->Swap, 0x450u);
            }
            info = sizeof(*i);
            st = STATUS_SUCCESS;
        }
    } else if (code == IOCTL_MCPU_DMA_COPY || code == IOCTL_MCPU_DMA_DIRTY) {
        PUCHAR out = irp->MdlAddress ? (PUCHAR)MmGetSystemAddressForMdlSafe(irp->MdlAddress, NormalPagePriority) : NULL;
        const UCHAR *dma = (const UCHAR *)x->DmaVa;
        if (!dma) {
            st = STATUS_DEVICE_NOT_READY;
        } else if (!out) {
            st = STATUS_INVALID_PARAMETER;
        } else if (code == IOCTL_MCPU_DMA_COPY) {
            MCPU_DMA_COPY_REQ r;
            if (inLen < sizeof(r)) {
                st = STATUS_INVALID_PARAMETER;
            } else {
                RtlCopyMemory(&r, buf, sizeof(r));
                if (r.Length == 0 || (r.Offset & 3u) || (r.Length & 3u) || r.Offset >= x->DmaBytes ||
                    r.Length > x->DmaBytes - r.Offset || outLen < r.Length) {
                    st = STATUS_INVALID_PARAMETER;
                } else {
                    __sync_synchronize();   /* full fence: read the buffer only after the caller saw the sequence word */
                    RtlCopyMemory(out, dma + r.Offset, r.Length);
                    info = r.Length;
                    st = STATUS_SUCCESS;
                }
            }
        } else if (x->Scn2) {
            st = STATUS_NOT_SUPPORTED;        /* SCN1 list format only */
        } else {
            MCPU_DMA_DIRTY_REQ r;
            if (inLen < sizeof(r)) {
                st = STATUS_INVALID_PARAMETER;
            } else {
                RtlCopyMemory(&r, buf, sizeof(r));
                if (r.Count > 4096u || outLen < r.Count * 68u) {
                    st = STATUS_INVALID_PARAMETER;
                } else {
                    const ULONG *list = (const ULONG *)(dma + DMA_LIST_OFF);
                    __sync_synchronize();   /* full fence: read the buffer only after the caller saw the sequence word */
                    RtlCopyMemory(out, list, r.Count * 4u);           /* raw entries as the card wrote them */
                    for (ULONG k = 0; k < r.Count; k++) {
                        ULONG e = list[k];
                        ULONG line = (x->Swap ? bswap32(e) : e) & 0xfffu; /* 4096 lines: always inside the image */
                        RtlCopyMemory(out + r.Count * 4u + k * 64u, dma + line * 64u, 64u);
                    }
                    info = r.Count * 68u;
                    st = STATUS_SUCCESS;
                }
            }
        }
    } else if (code == IOCTL_MCPU_WRITE32) {
        MCPU_WRITE_REQ *w = (MCPU_WRITE_REQ *)buf;
        if (inLen < 8u) {
            st = STATUS_INVALID_PARAMETER;
        } else {
            ULONG off = w->Offset, cnt = w->Count;
            if (!range_ok(off, cnt) || inLen < 8u + cnt * 4u) {
                st = STATUS_INVALID_PARAMETER;
            } else if (off < DMA_CFG_HI && off + cnt * 4u > DMA_CFG_LO) {
                st = STATUS_ACCESS_DENIED;            /* only the driver programs the DMA fence */
            } else {
                for (ULONG k = 0; k < cnt; k++)
                    WRITE_REGISTER_ULONG((PULONG)(x->Bar + (off / 4u) + k), w->Data[k]);
                st = STATUS_SUCCESS;
            }
        }
    } else {
        st = STATUS_INVALID_DEVICE_REQUEST;
    }
    ExReleaseFastMutex(&x->Lock);
    IoReleaseRemoveLock(&x->RemoveLock, irp);
    return complete(irp, st, info);
}

static NTSTATUS add_device(PDRIVER_OBJECT drv, PDEVICE_OBJECT pdo)
{
    PDEVICE_OBJECT dev = NULL;
    if (InterlockedIncrement(&g_Instances) != 1) {   /* one board only */
        InterlockedDecrement(&g_Instances);
        return STATUS_TOO_MANY_NODES;
    }
    NTSTATUS st = IoCreateDevice(drv, sizeof(DEV_EXT), &g_DevName, FILE_DEVICE_MCPU,
                                 FILE_DEVICE_SECURE_OPEN, TRUE /* exclusive */, &dev);
    if (!NT_SUCCESS(st)) {
        InterlockedDecrement(&g_Instances);
        return st;
    }
    DEV_EXT *x = (DEV_EXT *)dev->DeviceExtension;
    RtlZeroMemory(x, sizeof(*x));
    x->Self = dev;
    x->Pdo = pdo;
    IoInitializeRemoveLock(&x->RemoveLock, MCPU_POOL_TAG, 0, 0);
    ExInitializeFastMutex(&x->Lock);
    x->Lower = IoAttachDeviceToDeviceStack(dev, pdo);
    if (!x->Lower) {
        IoDeleteDevice(dev);
        InterlockedDecrement(&g_Instances);
        return STATUS_NO_SUCH_DEVICE;
    }
    st = IoCreateSymbolicLink(&g_LinkName, &g_DevName);
    x->LinkMade = NT_SUCCESS(st);
    dev->Flags |= DO_POWER_PAGABLE;
    dev->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

static void driver_unload(PDRIVER_OBJECT drv)
{
    UNREFERENCED_PARAMETER(drv);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING reg)
{
    UNREFERENCED_PARAMETER(reg);
    RtlInitUnicodeString(&g_DevName, L"\\Device\\McpuBar0");
    RtlInitUnicodeString(&g_LinkName, L"\\DosDevices\\McpuBar0");
    for (int i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++)
        drv->MajorFunction[i] = dispatch_passthru;
    drv->MajorFunction[IRP_MJ_CREATE] = dispatch_create_close;
    drv->MajorFunction[IRP_MJ_CLOSE] = dispatch_create_close;
    drv->MajorFunction[IRP_MJ_CLEANUP] = dispatch_create_close;
    drv->MajorFunction[IRP_MJ_DEVICE_CONTROL] = dispatch_ioctl;
    drv->MajorFunction[IRP_MJ_PNP] = dispatch_pnp;
    drv->MajorFunction[IRP_MJ_POWER] = dispatch_power;
    drv->DriverExtension->AddDevice = add_device;
    drv->DriverUnload = driver_unload;
    return STATUS_SUCCESS;
}
