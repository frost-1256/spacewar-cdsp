// SPDX-License-Identifier: MIT
// Client for the GLINK kernel interface of qcglink7325.sys (SM7325 / Nothing Phone (1) "spacewar").
//
// Used by EpiCdsp.sys on edge "cdsp", channel "fastrpcglink-apps-dsp".
// The ABI part compiles everywhere; the client needs a kernel build or EPI_GLINK_HOST_SHIM.
#pragma once

#ifdef _KERNEL_MODE
#include <ntddk.h>
#else
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <stddef.h>

// ---------------------------------------------------------------------------------------------------------------
// ABI
// ---------------------------------------------------------------------------------------------------------------

#define EPI_GLINK_DEVICE_NAME       L"\\Device\\GLINK"

// PnP device interface class of the GLINK device: {f9d15453-8335-434c-aa72-fcd925f135f3}
#define EPI_GLINK_DEVICE_CLASS_GUID { 0xf9d15453, 0x8335, 0x434c, { 0xaa, 0x72, 0xfc, 0xd9, 0x25, 0xf1, 0x35, 0xf3 } }
// IRP_MN_QUERY_INTERFACE type: {dc424aec-4d0f-4a41-8ea6-b33f4ccadf28}
#define EPI_GLINK_INTERFACE_GUID    { 0xdc424aec, 0x4d0f, 0x4a41, { 0x8e, 0xa6, 0xb3, 0x3f, 0x4c, 0xca, 0xdf, 0x28 } }

#define EPI_GLINK_INTERFACE_VERSION 1
#define EPI_GLINK_LINK_ID_VERSION   1
#define EPI_GLINK_MAX_NAME          32

#define EPI_GLINK_XPORT_SMEM        "SMEM"
#define EPI_GLINK_EDGE_CDSP         "cdsp"
#define EPI_GLINK_CHANNEL_FASTRPC   "fastrpcglink-apps-dsp"

typedef INT32 GLINK_STATUS;
#define GLINK_STATUS_SUCCESS            0
#define GLINK_STATUS_INVALID_PARAM      (-1)
#define GLINK_STATUS_OUT_OF_RESOURCES   (-3)
#define GLINK_STATUS_NO_TRANSPORT       (-4)
#define GLINK_STATUS_NO_INTENT          (-5)
#define GLINK_STATUS_CHANNEL_NOT_OPEN   (-6)
#define GLINK_STATUS_CHANNEL_CLOSED     (-7)
#define GLINK_STATUS_INTENT_TIMEOUT     (-12)

// Channel state events
#define GLINK_EVENT_CONNECTED           0
#define GLINK_EVENT_LOCAL_DISCONNECTED  1
#define GLINK_EVENT_REMOTE_DISCONNECTED 2

// Link state
#define GLINK_LINK_UP                   0
#define GLINK_LINK_DOWN                 1

// glink_tx / glink_txv options
#define GLINK_TX_REQ_INTENT             0x1
#define GLINK_TX_TRACER_PKT             0x4

typedef struct _GLINK_CHANNEL* GLINK_HANDLE;
typedef struct _GLINK_LINK*    GLINK_LINK_HANDLE;

typedef void    (*GLINK_RX_CB)(GLINK_HANDLE Handle, void* Priv, void* PktPriv, void* Ptr, size_t Size, size_t IntentUsed);
typedef void    (*GLINK_RX_TRACER_CB)(GLINK_HANDLE Handle, void* Priv, void* PktPriv, void* Ptr, size_t Size);
typedef void*   (*GLINK_BUFFER_PROVIDER)(void* Iovec, size_t Offset, size_t* Size);
typedef void    (*GLINK_RXV_CB)(GLINK_HANDLE Handle, void* Priv, void* PktPriv, void* Iovec, size_t Size, size_t IntentUsed,
                                GLINK_BUFFER_PROVIDER VProvider, GLINK_BUFFER_PROVIDER PProvider);
typedef void    (*GLINK_TX_DONE_CB)(GLINK_HANDLE Handle, void* Priv, void* PktPriv, void* Ptr, size_t Size);
typedef void    (*GLINK_STATE_CB)(GLINK_HANDLE Handle, void* Priv, UINT32 Event);
typedef BOOLEAN (*GLINK_RX_INTENT_REQ_CB)(GLINK_HANDLE Handle, void* Priv, size_t ReqSize);
typedef void    (*GLINK_RX_INTENT_CB)(GLINK_HANDLE Handle, void* Priv, size_t Size);
typedef void    (*GLINK_RX_SIGS_CB)(GLINK_HANDLE Handle, void* Priv, UINT32 PrevSigs, UINT32 CurrSigs);
typedef void    (*GLINK_ABORT_CB)(GLINK_HANDLE Handle, void* Priv, void* PktPriv);

typedef struct _GLINK_LINK_INFO
{
    const char* Xport;
    const char* RemoteSs;
    UINT32      LinkState;
} GLINK_LINK_INFO;
typedef void (*GLINK_LINK_STATE_CB)(GLINK_LINK_INFO* Info, void* Priv);

typedef struct _GLINK_LINK_ID
{
    UINT32              Version;
    const char*         Xport;
    const char*         RemoteSs;
    GLINK_LINK_STATE_CB LinkNotifier;
    GLINK_LINK_HANDLE   Handle;
} GLINK_LINK_ID;

typedef struct _GLINK_OPEN_CONFIG
{
    const char*            Transport;
    const char*            RemoteSs;
    const char*            Name;
    UINT32                 Options;
    UINT32                 Reserved1C;
    void*                  Priv;
    GLINK_RX_CB            NotifyRx;
    GLINK_RX_TRACER_CB     NotifyRxTracer;
    GLINK_RXV_CB           NotifyRxv;
    GLINK_TX_DONE_CB       NotifyTxDone;
    GLINK_STATE_CB         NotifyState;
    GLINK_RX_INTENT_REQ_CB NotifyRxIntentReq;
    GLINK_RX_INTENT_CB     NotifyRxIntent;
    GLINK_RX_SIGS_CB       NotifyRxSigs;
    GLINK_ABORT_CB         NotifyRxAbort;
    GLINK_ABORT_CB         NotifyTxAbort;
    UINT32                 RxIntentReqTimeoutMs;
    UINT32                 Reserved7C;
    void*                  Allocate;
    void*                  Deallocate;
} GLINK_OPEN_CONFIG;

typedef struct _GLINK_INTERFACE
{
    UINT16 Size;
    UINT16 Version;
    UINT32 Reserved04;
    void*  Context;
    void (*InterfaceReference)(void* Context);
    void (*InterfaceDereference)(void* Context);
    GLINK_STATUS (*RegisterLinkStateCb)(GLINK_LINK_ID* LinkId, void* Priv);
    GLINK_STATUS (*DeregisterLinkStateCb)(GLINK_LINK_HANDLE Handle);
    GLINK_STATUS (*Open)(GLINK_OPEN_CONFIG* Cfg, GLINK_HANDLE* Handle);
    GLINK_STATUS (*Close)(GLINK_HANDLE Handle);
    GLINK_STATUS (*Tx)(GLINK_HANDLE Handle, const void* PktPriv, const void* Data, size_t Size, UINT32 Options);
    GLINK_STATUS (*Txv)(GLINK_HANDLE Handle, const void* PktPriv, void* Iovec, size_t Size,
                        GLINK_BUFFER_PROVIDER VProvider, GLINK_BUFFER_PROVIDER PProvider, UINT32 Options);
    GLINK_STATUS (*QueueRxIntent)(GLINK_HANDLE Handle, const void* PktPriv, size_t Size);
    GLINK_STATUS (*RxDone)(GLINK_HANDLE Handle, const void* Ptr, BOOLEAN Reuse);
    GLINK_STATUS (*SigsSet)(GLINK_HANDLE Handle, UINT32 Sigs);
    GLINK_STATUS (*SigsLocalGet)(GLINK_HANDLE Handle, UINT32* Sigs);
    GLINK_STATUS (*SigsRemoteGet)(GLINK_HANDLE Handle, UINT32* Sigs);
    GLINK_STATUS (*QosLatency)(GLINK_HANDLE Handle, UINT32 LatencyUs, size_t PktSize);
    GLINK_STATUS (*QosCancel)(GLINK_HANDLE Handle);
    GLINK_STATUS (*QosStart)(GLINK_HANDLE Handle);
    UINT32       (*QosGetRampTime)(GLINK_HANDLE Handle, size_t PktSize);
    UINT32       (*TracerPktInit)(void* Data, size_t Size, const void* Params);
    UINT32       (*TracerPktSetEventCfg)(void* Data, UINT16 GlinkCfg, UINT32 ClientCfg);
    UINT32       (*TracerPktLogEvent)(void* Data, UINT16 EventId);
    UINT32       (*TracerPktGetSize)(void* Data);
    UINT32       (*TracerPktCopy)(void* Dst, UINT32 DstSize, const void* Src, UINT32 SrcSize);
} GLINK_INTERFACE;

static_assert(sizeof(void*) == 8, "64-bit only");
static_assert(sizeof(GLINK_INTERFACE) == 0xC0, "GLINK_INTERFACE");
static_assert(offsetof(GLINK_INTERFACE, RegisterLinkStateCb) == 0x20, "GLINK_INTERFACE");
static_assert(offsetof(GLINK_INTERFACE, Open) == 0x30, "GLINK_INTERFACE");
static_assert(offsetof(GLINK_INTERFACE, Tx) == 0x40, "GLINK_INTERFACE");
static_assert(offsetof(GLINK_INTERFACE, QueueRxIntent) == 0x50, "GLINK_INTERFACE");
static_assert(offsetof(GLINK_INTERFACE, RxDone) == 0x58, "GLINK_INTERFACE");
static_assert(offsetof(GLINK_INTERFACE, TracerPktCopy) == 0xB8, "GLINK_INTERFACE");
static_assert(sizeof(GLINK_OPEN_CONFIG) == 0x90, "GLINK_OPEN_CONFIG");
static_assert(sizeof(GLINK_LINK_ID) == 0x28, "GLINK_LINK_ID");
static_assert(sizeof(GLINK_LINK_INFO) == 0x18, "GLINK_LINK_INFO");

// ---------------------------------------------------------------------------------------------------------------
// Client
// ---------------------------------------------------------------------------------------------------------------
#if defined(_KERNEL_MODE) || defined(EPI_GLINK_HOST_SHIM)

typedef struct _EPI_GLINK_CLIENT_CONFIG
{
    const char* Edge;
    const char* Channel;
    UINT32      IntentCount;
    UINT32      IntentSize;
    void*       Ctx;
    void (*OnReceive)(void* Ctx, const void* Data, size_t Size);
    void (*OnState)(void* Ctx, BOOLEAN Connected);
    void (*OnLost)(void* Ctx);
} EPI_GLINK_CLIENT_CONFIG;

class EpiGlinkClient
{
public:
    NTSTATUS Start(const EPI_GLINK_CLIENT_CONFIG* Cfg);
    NTSTATUS Stop();
    NTSTATUS WaitConnected(UINT32 TimeoutMs);
    NTSTATUS Send(const void* Data, UINT32 Size);
    static BOOLEAN SendThunk(void* Client, const void* Data, UINT32 Size);

private:
    struct CbGuard;
    struct TX_BUFFER;

    static void    OnLinkState(GLINK_LINK_INFO* Info, void* Priv);
    static void    OnRx(GLINK_HANDLE Handle, void* Priv, void* PktPriv, void* Ptr, size_t Size, size_t IntentUsed);
    static void    OnTxDone(GLINK_HANDLE Handle, void* Priv, void* PktPriv, void* Ptr, size_t Size);
    static void    OnTxAbort(GLINK_HANDLE Handle, void* Priv, void* PktPriv);
    static void    OnChannelState(GLINK_HANDLE Handle, void* Priv, UINT32 Event);
    static BOOLEAN OnRxIntentReq(GLINK_HANDLE Handle, void* Priv, size_t ReqSize);
    static void    OnRxIntent(GLINK_HANDLE Handle, void* Priv, size_t Size);
    static void    OnRxSigs(GLINK_HANDLE Handle, void* Priv, UINT32 PrevSigs, UINT32 CurrSigs);
    static void    OnRxAbort(GLINK_HANDLE Handle, void* Priv, void* PktPriv);
    static void    ThreadEntry(void* Ctx);

    void     ThreadMain();
    BOOLEAN  OpenChannel();
    void     GoOnline();
    void     GoOffline();
    BOOLEAN  CloseChannel();
    BOOLEAN  Drained(UINT32 TimeoutMs);
    void     ReleaseInterface();

    enum STATE { StateIdle = 0, StateRunning, StateStopping };

    EPI_GLINK_CLIENT_CONFIG m_Cfg;
    char                    m_Edge[EPI_GLINK_MAX_NAME];
    char                    m_Channel[EPI_GLINK_MAX_NAME];
    GLINK_INTERFACE         m_If;
    void*                   m_Target;
    STATE                   m_State;
    void*                   m_Thread;
    GLINK_LINK_HANDLE       m_Link;
    GLINK_HANDLE            m_Handle;

    volatile LONG           m_LinkUp;
    volatile LONG           m_RemoteOpened;
    volatile LONG           m_NeedClose;
    volatile LONG           m_ActiveCallbacks;
    volatile LONG           m_PendingTx;
    volatile LONG           m_ExtraIntents;
    BOOLEAN                 m_ChannelOpen;
    BOOLEAN                 m_Online;

    EX_RUNDOWN_REF          m_TxRundown;
    KEVENT                  m_WakeEvent;
    KEVENT                  m_StopEvent;
    KEVENT                  m_OnlineEvent;
    KEVENT                  m_ClosedEvent;
};

NTSTATUS EpiGlinkAcquireInterface(GLINK_INTERFACE* If, void** Target);
void     EpiGlinkReleaseTarget(void* Target);

#endif
