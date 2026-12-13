#pragma once

#include "defs.h"

#include <ydb/core/protos/checksum_operation.pb.h>
#include <ydb/library/actors/core/event_local.h>
#include <ydb/library/actors/core/event_pb.h>

namespace NKikimr::NSchemeShard {

    struct TEvChecksum {
        static constexpr auto WorkerLease = TDuration::Minutes(2);
        static constexpr auto HistoryRetention = TDuration::Days(7);
        static constexpr auto HeartbeatInterval = TDuration::Seconds(30);

        enum EEv {
            EvStartRequest = EventSpaceBegin(TKikimrEvents::ES_CHECKSUM_TABLE),
            EvUpdateRequest,
            EvOperationRequest,
            EvResponse,
            EvExpire,
            EvRecoverRequest,
            EvEnd
        };
        static_assert(EvEnd < EventSpaceEnd(TKikimrEvents::ES_CHECKSUM_TABLE));

        template <ui32 EventType, typename TRecord>
        struct TEvent: TEventPB<TEvent<EventType, TRecord>, TRecord, EventType> {
            using TBase = TEventPB<TEvent<EventType, TRecord>, TRecord, EventType>;
            using TBase::TBase;
        };

        using TEvStartRequest = TEvent<EvStartRequest, NKikimrChecksum::TStartRequest>;
        using TEvRecoverRequest = TEvent<EvRecoverRequest, NKikimrChecksum::TRecoverRequest>;
        using TEvUpdateRequest = TEvent<EvUpdateRequest, NKikimrChecksum::TUpdateRequest>;
        using TOperationRequest = NKikimrChecksum::TOperationRequest;
        struct TEvOperationRequest: TEventPB<TEvOperationRequest, TOperationRequest, EvOperationRequest> {
            TEvOperationRequest() = default;
            TEvOperationRequest(TOperationRequest::EAction action, const TString& database, const TString& userToken,
                                const TString& id) {
                Record.SetAction(action);
                Record.SetDatabaseName(database);
                Record.SetUserToken(userToken);
                Record.SetOperationId(id);
            }
            TEvOperationRequest(const TString& database, const TString& userToken, ui64 pageSize,
                                const TString& pageToken)
                : TEvOperationRequest(TOperationRequest::LIST, database, userToken, {})
            {
                Record.SetPageSize(pageSize);
                Record.SetPageToken(pageToken);
            }
        };
        using TEvResponse = TEvent<EvResponse, NKikimrChecksum::TResponse>;

        struct TEvExpire: TEventLocal<TEvExpire, EvExpire> {
            explicit TEvExpire(TInstant deadline) : Deadline(deadline) {}
            const TInstant Deadline;
        };
    };

} // namespace NKikimr::NSchemeShard
