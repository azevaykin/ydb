#pragma once

#include <ydb/core/kqp/common/result_set_format/settings/settings.h>
#include <ydb/core/protos/checksum_operation.pb.h>
#include <ydb/library/actors/core/actor.h>

namespace NKikimr::NKqp {

struct TChecksumExecution {
    NKikimrChecksum::TStartRequest Start;
    std::optional<NFormats::TFormatsSettings> StreamFormat;
    TInstant PoolDeadline = TInstant::Max();
};

NActors::IActor* CreateChecksumJob(NKikimrChecksum::TStartRequest start, ui64 schemeShard,
    NActors::TActorId sqlWaiter, TString poolId, TInstant poolDeadline, TString parentSessionId);
NActors::IActor* CreateChecksumRecovery(const NKikimrChecksum::TRecoverRequest& request);

} // namespace NKikimr::NKqp
