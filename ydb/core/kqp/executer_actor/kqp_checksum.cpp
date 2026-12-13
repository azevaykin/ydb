#include "kqp_checksum.h"

#include <ydb/core/base/appdata.h>
#include <ydb/core/base/tablet_pipecache.h>
#include <ydb/core/kqp/common/events/events.h>
#include <ydb/core/kqp/common/events/script_executions.h>
#include <ydb/core/kqp/common/simple/services.h>
#include <ydb/core/kqp/script_executions/common/kqp_script_executions.h>
#include <ydb/core/tx/schemeshard/schemeshard_checksum.h>
#include <ydb/core/util/ulid.h>
#include <ydb/library/actors/core/actor_bootstrapped.h>
#include <ydb/library/sql_identifier/sql_identifier.h>
#include <ydb/public/sdk/cpp/include/ydb-cpp-sdk/client/result/result.h>
#include <yql/essentials/public/issue/yql_issue_message.h>

#include <util/generic/size_literals.h>
#include <util/string/builder.h>
#include <util/string/escape.h>

namespace NKikimr::NKqp {
namespace {

using NSchemeShard::TEvChecksum;

class TChecksumJob : public TActorBootstrapped<TChecksumJob> {
public:
    TChecksumJob(TString database, TString operationId, ui64 schemeShard, TActorId sqlWaiter = {})
        : Database(std::move(database))
        , ExecutionId(MakeChecksumScriptExecutionId(TULID(operationId).ToString()))
        , SubmitDeadline(TULID(operationId).GetTime() + TEvChecksum::WorkerLease)
        , SchemeShard(schemeShard)
        , SqlWaiter(sqlWaiter)
    {
        Update.SetOperationId(std::move(operationId));
    }

    TChecksumJob(NKikimrChecksum::TStartRequest start, ui64 schemeShard, TActorId sqlWaiter,
                 const TString& poolId, TInstant poolDeadline, const TString& parentSessionId)
        : TChecksumJob(start.GetDatabaseName(), start.GetOperationId(), schemeShard, sqlWaiter)
    {
        Submission = MakeHolder<TEvKqp::TEvScriptRequest>();
        Submission->ChecksumPoolDeadline = poolDeadline;
        Submission->ExecutionId = ExecutionId;
        Submission->ChecksumParentSessionId = parentSessionId;
        Submission->ForgetAfter = TEvChecksum::HistoryRetention;
        Submission->ResultsTtl = TEvChecksum::HistoryRetention;
        if (!start.GetUserToken().empty()) {
            Submission->Record.SetUserToken(start.GetUserToken());
            Owner = NACLib::TUserToken(start.GetUserToken()).GetUserSID();
        }
        auto* request = Submission->Record.MutableRequest();
        request->SetAction(NKikimrKqp::QUERY_ACTION_EXECUTE);
        request->SetType(NKikimrKqp::QUERY_TYPE_SQL_GENERIC_SCRIPT);
        request->SetDatabase(Database);
        request->SetPoolId(poolId);
        request->SetCollectStats(Ydb::Table::QueryStatsCollection::STATS_COLLECTION_BASIC);
        request->SetQuery(TStringBuilder() << "CHECKSUM TABLE " << QuoteYqlIdentifier(start.GetPath())
            << " WITH (ALGORITHM = \"" << EscapeC(start.GetAlgorithm()) << "\")");
        request->MutableTxControl()->mutable_begin_tx()->mutable_snapshot_read_only();
        request->MutableTxControl()->set_commit_tx(true);
        Registration.emplace(std::move(start));
    }

    explicit TChecksumJob(const NKikimrChecksum::TRecoverRequest& recovery)
        : TChecksumJob(recovery.GetDatabaseName(), recovery.GetOperationId(), recovery.GetSchemeShardId())
    {
        if (!recovery.GetOwnerSID().empty()) {
            Owner = recovery.GetOwnerSID();
        }
        CancelRequested = recovery.GetCancelRequested();
        Update.SetRecoveryCookie(recovery.GetRecoveryCookie());
    }

    void Bootstrap() {
        if (Registration) {
            Registration->SetTenantName(AppData()->TenantName);
        }
        Become(&TChecksumJob::StateWork);
        LastContact = TActivationContext::Now();
        Heartbeat();
    }

private:
    STATEFN(StateWork) {
        switch (ev->GetTypeRewrite()) {
            hFunc(TEvChecksum::TEvResponse, Handle);
            hFunc(TEvKqp::TEvScriptResponse, Handle);
            hFunc(TEvGetScriptExecutionOperationResponse, Handle);
            hFunc(TEvFetchScriptResultsResponse, Handle);
            hFunc(TEvCancelScriptExecutionOperationResponse, Handle);
            hFunc(TEvents::TEvWakeup, Handle);
        }
    }

    void SendToRegistry() {
        IEventBase* message;
        if (Registration) {
            message = new TEvChecksum::TEvStartRequest(*Registration);
        } else {
            message = new TEvChecksum::TEvUpdateRequest(Update);
        }
        Send(MakePipePerNodeCacheID(EPipePerNodeCache::Leader),
            new TEvPipeCache::TEvForward(message, SchemeShard, /*subscribe=*/false));
    }

    void Heartbeat() {
        if (TActivationContext::Now() - LastContact >= TEvChecksum::WorkerLease) {
            auto response = MakeHolder<TEvChecksum::TEvResponse>();
            response->Record.SetStatus(Ydb::StatusIds::UNAVAILABLE);
            response->Record.AddIssues()->set_message("Lost contact with the checksum operation registry");
            return Reply(std::move(response));
        }
        SendToRegistry();
        Schedule(TEvChecksum::HeartbeatInterval, new TEvents::TEvWakeup);
    }

    void Handle(TEvents::TEvWakeup::TPtr& ev) {
        if (ev->Get()->Tag == 0) {
            Heartbeat();
        }
        if (TActivationContext::Now() >= NextProbe) {
            CheckScript();
        }
    }

    void Handle(TEvChecksum::TEvResponse::TPtr& ev) {
        const auto& response = ev->Get()->Record;
        LastContact = TActivationContext::Now();
        if (response.GetStatus() != Ydb::StatusIds::SUCCESS || response.GetOperation().HasEndTimeUs()) {
            return Reply(ev->Release());
        }
        CancelRequested |= response.GetOperation().GetCancelRequested();
        if (Observing) {
            return;
        }
        Observing = true;
        Registration.reset();
        if (Submission) {
            if (CancelRequested || Submission->ChecksumPoolDeadline <= LastContact) {
                return Finish(Ydb::StatusIds::CANCELLED, {NYql::TIssue("Checksum cancelled before submission")});
            }
            if (LastContact >= SubmitDeadline) {
                return Finish(Ydb::StatusIds::UNAVAILABLE, {NYql::TIssue("Checksum submission deadline expired")});
            }
            Send(MakeKqpProxyID(SelfId().NodeId()), Submission.Release());
            return PollLater();
        }
        CheckScript();
    }

    void Handle(TEvKqp::TEvScriptResponse::TPtr& ev) {
        switch (const auto status = ev->Get()->Status) {
            case Ydb::StatusIds::BAD_REQUEST:
            case Ydb::StatusIds::UNAUTHORIZED:
            case Ydb::StatusIds::UNSUPPORTED:
                return Finish(status, ev->Get()->Issues);
            default:
                // A failed acknowledgement may follow a committed creation.
                return;
        }
    }

    template <class T>
    void SendScriptRequest(THolder<T> request) {
        // A missing native reply must not stall this checksum indefinitely.
        NextProbe = TActivationContext::Now() + TEvChecksum::WorkerLease;
        request->AllowChecksumScript = true;
        Send(MakeKqpProxyID(SelfId().NodeId()), request.Release());
    }

    void CheckScript() {
        if (Update.HasStatus()) {
            return;
        }
        auto id = OperationIdFromExecutionId(ExecutionId);
        if (CancelRequested && !CancelDelivered) {
            using TCancel = TEvCancelScriptExecutionOperation;
            SendScriptRequest(MakeHolder<TCancel>(Database, std::move(id), Owner,
                TCancel::TSettings{.FailOnNotFound = false, .FailOnAlreadyStopped = false}));
        } else {
            SendScriptRequest(MakeHolder<TEvGetScriptExecutionOperation>(Database, std::move(id), Owner, false));
        }
    }

    void PollLater() {
        NextProbe = TActivationContext::Now() + PollDelay;
        Schedule(PollDelay, new TEvents::TEvWakeup(1));
        PollDelay = Min(PollDelay * 2, TDuration::Seconds(5));
    }

    void Missing() {
        if (TActivationContext::Now() < SubmitDeadline) {
            return PollLater();
        }
        Finish(CancelRequested ? Ydb::StatusIds::CANCELLED : Ydb::StatusIds::UNAVAILABLE,
            {NYql::TIssue("Checksum script execution was not found")});
    }

    void Handle(TEvCancelScriptExecutionOperationResponse::TPtr& ev) {
        const auto& response = *ev->Get();
        if (response.Status != Ydb::StatusIds::SUCCESS) {
            return PollLater();
        }
        if (!response.ExecutionEntryExists) {
            return Missing();
        }
        CancelDelivered = true;
        CheckScript();
    }

    void Handle(TEvGetScriptExecutionOperationResponse::TPtr& ev) {
        const auto& response = *ev->Get();
        if (response.RequestStatus != Ydb::StatusIds::SUCCESS) {
            return PollLater();
        }
        if (!response.ExecutionEntryExists) {
            return Missing();
        }
        if (response.Metadata) {
            Ydb::Query::ExecuteScriptMetadata metadata;
            if (response.Metadata->UnpackTo(&metadata) && !metadata.exec_stats().query_phases().empty()) {
                ui64 bytes = 0;
                for (const auto& phase : metadata.exec_stats().query_phases()) {
                    for (const auto& table : phase.table_access()) {
                        bytes += table.reads().bytes();
                    }
                }
                Update.SetBytesProcessed(bytes);
            }
        }
        if (!response.Ready) {
            return PollLater();
        }
        if (response.Status != Ydb::StatusIds::SUCCESS) {
            return Finish(response.Status, response.Issues);
        }
        SendScriptRequest(MakeHolder<TEvFetchScriptResultsRequest>(Database, ExecutionId, Owner, 0, 0, 1, 1_MB,
            TActivationContext::Now() + TEvChecksum::WorkerLease));
    }

    void Handle(TEvFetchScriptResultsResponse::TPtr& ev) {
        auto& response = *ev->Get();
        if (response.ResultSetNotReady || response.Status == Ydb::StatusIds::UNAVAILABLE
            || response.Status == Ydb::StatusIds::OVERLOADED || response.Status == Ydb::StatusIds::TIMEOUT) {
            return PollLater();
        }
        if (response.Status != Ydb::StatusIds::SUCCESS) {
            return Finish(response.Status, response.Issues);
        }
        try {
            Y_ENSURE(response.ResultSet && !response.HasMoreResults, "Expected one checksum row");
            NYdb::TResultSetParser row{NYdb::TResultSet{std::move(*response.ResultSet)}};
            Y_ENSURE(row.RowsCount() == 1 && row.TryNextRow(), "Expected one checksum row");
            auto* result = Update.MutableResult();
            result->set_algorithm(row.ColumnParser("algorithm").GetUtf8());
            result->set_count(row.ColumnParser("count").GetUint64());
            result->set_hash(row.ColumnParser("hash").GetString());
            result->set_version(row.ColumnParser("version").GetUint32());
        } catch (const std::exception& e) {
            Update.ClearResult();
            return Finish(Ydb::StatusIds::INTERNAL_ERROR, {NYql::TIssue(e.what())});
        }
        Finish(Ydb::StatusIds::SUCCESS, response.Issues);
    }

    void Finish(Ydb::StatusIds::StatusCode status, const NYql::TIssues& issues) {
        if (!Update.HasStatus()) {
            NextProbe = TInstant::Max();
            Update.SetStatus(status);
            NYql::IssuesToMessage(issues, Update.MutableIssues());
            SendToRegistry();
        }
    }

    void Reply(THolder<TEvChecksum::TEvResponse> response) {
        if (SqlWaiter) {
            Send(SqlWaiter, response.Release());
        }
        PassAway();
    }

    const TString Database;
    const TString ExecutionId;
    const TInstant SubmitDeadline;
    const ui64 SchemeShard;
    const TActorId SqlWaiter;
    std::optional<TString> Owner;
    std::optional<NKikimrChecksum::TStartRequest> Registration;
    THolder<TEvKqp::TEvScriptRequest> Submission;
    NKikimrChecksum::TUpdateRequest Update;
    TInstant LastContact;
    TInstant NextProbe = TInstant::Max();
    TDuration PollDelay = TDuration::MilliSeconds(100);
    bool Observing = false;
    bool CancelRequested = false;
    bool CancelDelivered = false;
};

} // namespace

IActor* CreateChecksumJob(NKikimrChecksum::TStartRequest start, ui64 schemeShard, TActorId sqlWaiter,
        TString poolId, TInstant poolDeadline, TString parentSessionId) {
    return new TChecksumJob(std::move(start), schemeShard, sqlWaiter, poolId, poolDeadline, parentSessionId);
}

IActor* CreateChecksumRecovery(const NKikimrChecksum::TRecoverRequest& request) {
    return new TChecksumJob(request);
}

} // namespace NKikimr::NKqp
