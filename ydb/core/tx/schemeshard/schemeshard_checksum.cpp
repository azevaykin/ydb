#include "schemeshard_impl.h"

#include <ydb/core/base/auth.h>
#include <ydb/core/kqp/common/simple/services.h>
#include <ydb/core/sys_view/common/resolver.h>
#include <ydb/core/util/ulid.h>
#include <yql/essentials/public/issue/yql_issue.h>

#include <library/cpp/random_provider/random_provider.h>

#include <algorithm>
#include <iterator>

namespace NKikimr::NSchemeShard {

    using namespace NTabletFlatExecutor;

    namespace {

        constexpr ui32 ExpiryBatchSize = 1000;

        void AddError(google::protobuf::RepeatedPtrField<Ydb::Issue::IssueMessage>* issues, const TString& message) {
            auto* issue = issues->Add();
            issue->set_severity(NYql::TSeverityIds::S_ERROR);
            issue->set_message(message);
        }

    } // namespace

    bool TSchemeShard::LoadChecksumOperations(NIceDb::TNiceDb& db) {
        auto rows = db.Table<Schema::ChecksumOperations>().Range().Select();
        if (!rows.IsReady()) {
            return false;
        }
        ChecksumOperations.clear();
        ChecksumDeadlines.clear();
        while (!rows.EndOfSet()) {
            const auto id = rows.GetValue<Schema::ChecksumOperations::OperationId>();
            auto& stored = ChecksumOperations[id];
            Y_ABORT_UNLESS(stored.ParseFromString(rows.GetValue<Schema::ChecksumOperations::Data>()));
            ChecksumDeadlines.emplace(stored.GetExpiresAtUs(), id);
            if (!rows.Next()) {
                return false;
            }
        }
        return true;
    }

    void TSchemeShard::PersistChecksumOperation(NKikimrChecksum::TStoredOperation& stored, TInstant deadline, NIceDb::TNiceDb& db) {
        const auto& id = stored.GetOperation().GetOperationId();
        ChecksumDeadlines.erase({stored.GetExpiresAtUs(), id});
        stored.SetExpiresAtUs(deadline.MicroSeconds());
        ChecksumDeadlines.emplace(stored.GetExpiresAtUs(), id);
        db.Table<Schema::ChecksumOperations>().Key(id).Update(
            NIceDb::TUpdate<Schema::ChecksumOperations::Data>(stored.SerializeAsString()));
    }

    void TSchemeShard::ForgetChecksumOperation(const TString& id, NIceDb::TNiceDb& db) {
        const auto& stored = ChecksumOperations.at(id);
        ChecksumDeadlines.erase({stored.GetExpiresAtUs(), id});
        db.Table<Schema::ChecksumOperations>().Key(id).Delete();
        ChecksumOperations.erase(id);
    }

    void TSchemeShard::ScheduleChecksumExpiry(const TActorContext& ctx) {
        if (ChecksumDeadlines.empty()) {
            return;
        }
        const auto deadline = TInstant::MicroSeconds(ChecksumDeadlines.begin()->first);
        if (!ChecksumExpiryScheduledAt || deadline < ChecksumExpiryScheduledAt) {
            ChecksumExpiryScheduledAt = deadline;
            auto* ev = new TEvChecksum::TEvExpire(deadline);
            if (deadline <= ctx.Now()) {
                ctx.Send(SelfId(), ev);
            } else {
                ctx.Schedule(deadline, ev);
            }
        }
    }

    struct TSchemeShard::TTxChecksum: TRwTxBase {
        explicit TTxChecksum(TSchemeShard* self, IEventHandle::TPtr request = {})
            : TRwTxBase(self)
            , Request(std::move(request))
        {
        }

        TTxType GetTxType() const override {
            return TXTYPE_CHECKSUM_OPERATION;
        }

        void Error(Ydb::StatusIds::StatusCode status, const TString& message) {
            Reply->Record.SetStatus(status);
            AddError(Reply->Record.MutableIssues(), message);
        }

        bool Matches(const NKikimrChecksum::TStoredOperation& stored, const TPath& database, const std::optional<TString>& ownerSID) const {
            const auto domain = TPathId::FromProto(stored.GetDomainPathId());
            return stored.HasWorker() && database.IsResolved() && !database.IsDeleted() && database.IsDomain() &&
                   domain == database.Base()->PathId && (!ownerSID || stored.GetOwnerSID() == *ownerSID);
        }

        void Start(const NKikimrChecksum::TStartRequest& req, NIceDb::TNiceDb& db, TInstant now) {
            if (req.GetOperationId().size() != 16 || !Request->Sender || req.GetPath().empty() || req.GetAlgorithm().empty() || req.GetDatabaseName().empty()) {
                return Error(Ydb::StatusIds::BAD_REQUEST, "Invalid checksum operation request");
            }
            const auto database = TPath::Resolve(req.GetDatabaseName(), Self);
            if (!database.IsResolved() || database.IsDeleted() || !database.IsDomain()) {
                return Error(Ydb::StatusIds::SCHEME_ERROR, "Checksum database does not exist");
            }
            if (database.IsUnderDomainUpgrade() || Self->InitState != TTenantInitState::Done ||
                (database->IsExternalSubDomainRoot() && !Self->IsRootPathId(database->PathId))) {
                return Error(Ydb::StatusIds::UNAVAILABLE, "Database SchemeShard is being upgraded");
            }
            NACLibProto::TUserToken userToken;
            if (!userToken.ParseFromString(req.GetUserToken())) {
                return Error(Ydb::StatusIds::BAD_REQUEST, "Invalid checksum operation user token");
            }
            const NACLib::TUserToken token(std::move(userToken));
            if (!req.GetUserToken().empty() && !TSecurityObject(database.Base()->Owner, database.GetEffectiveACL(), true).CheckAccess(NACLib::ConnectDatabase, token)) {
                return Error(Ydb::StatusIds::UNAUTHORIZED, "No permission to connect to the checksum database");
            }
            auto it = Self->ChecksumOperations.find(req.GetOperationId());
            if (it != Self->ChecksumOperations.end()) {
                auto& stored = it->second;
                if (!stored.HasWorker()) {
                    return Error(Ydb::StatusIds::NOT_FOUND, "Checksum operation was forgotten");
                }
                const auto& meta = stored.GetOperation().GetChecksum();
                if (!Matches(stored, database, token.GetUserSID()) || ActorIdFromProto(stored.GetWorker()) != Request->Sender || meta.path() != req.GetPath() || meta.algorithm() != req.GetAlgorithm()) {
                    return Error(Ydb::StatusIds::ALREADY_EXISTS, "Checksum operation ID is already in use");
                }
                if (!stored.GetOperation().HasEndTimeUs()) {
                    Self->PersistChecksumOperation(stored, now + TEvChecksum::WorkerLease, db);
                }
                *Reply->Record.MutableOperation() = stored.GetOperation();
                return;
            }
            if (TULID(req.GetOperationId()).GetTime() + TEvChecksum::WorkerLease <= now) {
                return Error(Ydb::StatusIds::NOT_FOUND, "Checksum operation request expired");
            }
            auto table = TPath::Resolve(req.GetPath(), Self);
            if (!table.IsResolved()) {
                NSysView::ISystemViewResolver::TSystemViewPath view;
                const auto parts = SplitPath(req.GetPath());
                if (NSysView::MaybeSystemViewPath(parts) && NSysView::GetSystemViewResolver().IsSystemViewPath(parts, view)) {
                    // Resolve the parent of the virtual .sys/<view> path.
                    table.Rise().Rise();
                }
            }
            if (!table.IsResolved() || table.IsDeleted() || table.GetPathIdForDomain() != database.Base()->PathId) {
                return Error(Ydb::StatusIds::SCHEME_ERROR, "Checksum table does not exist in this database");
            }

            if (!req.GetUserToken().empty() && !TSecurityObject(table.Base()->Owner, table.GetEffectiveACL(), table.Base()->IsContainer()).CheckAccess(NACLib::SelectRow, token)) {
                return Error(Ydb::StatusIds::SCHEME_ERROR, "Table does not exist or you do not have access permissions");
            }
            auto& stored = Self->ChecksumOperations[req.GetOperationId()];
            database.Base()->PathId.ToProto(stored.MutableDomainPathId());
            stored.SetOwnerSID(token.GetUserSID());
            stored.SetTenantName(req.GetTenantName().empty() ? req.GetDatabaseName() : req.GetTenantName());
            ActorIdToProto(Request->Sender, stored.MutableWorker());
            auto& op = *stored.MutableOperation();
            op.SetOperationId(req.GetOperationId());
            op.SetCreateTimeUs(now.MicroSeconds());
            auto& meta = *op.MutableChecksum();
            meta.set_path(req.GetPath());
            meta.set_algorithm(req.GetAlgorithm());
            Self->PersistChecksumOperation(stored, now + TEvChecksum::WorkerLease, db);
            *Reply->Record.MutableOperation() = op;
        }

        void Finish(NKikimrChecksum::TStoredOperation& stored, Ydb::StatusIds::StatusCode status,
                    TInstant now, NIceDb::TNiceDb& db) {
            auto& op = *stored.MutableOperation();
            op.SetEndTimeUs(now.MicroSeconds());
            op.SetStatus(status);
            Self->PersistChecksumOperation(stored, now + TEvChecksum::HistoryRetention, db);
            NotifyWorker(stored);
        }

        void NotifyWorker(const NKikimrChecksum::TStoredOperation& stored) {
            auto ev = MakeHolder<TEvChecksum::TEvResponse>();
            ev->Record.SetStatus(Ydb::StatusIds::SUCCESS);
            *ev->Record.MutableOperation() = stored.GetOperation();
            Notifications.emplace_back(ActorIdFromProto(stored.GetWorker()), std::move(ev));
        }

        void Update(const NKikimrChecksum::TUpdateRequest& req, NIceDb::TNiceDb& db, TInstant now) {
            auto* stored = Self->ChecksumOperations.FindPtr(req.GetOperationId());
            if (!stored || !stored->HasWorker() ||
                (ActorIdFromProto(stored->GetWorker()) != Request->Sender &&
                 (!req.GetRecoveryCookie() || req.GetRecoveryCookie() != stored->GetRecoveryCookie()))) {
                return Error(Ydb::StatusIds::NOT_FOUND, "Checksum operation not found");
            }
            auto& op = *stored->MutableOperation();
            if (op.HasEndTimeUs()) {
                *Reply->Record.MutableOperation() = op;
                return;
            }
            if (req.HasStatus() && (req.GetStatus() == Ydb::StatusIds::STATUS_CODE_UNSPECIFIED || (req.GetStatus() == Ydb::StatusIds::SUCCESS && !req.HasResult()))) {
                return Error(Ydb::StatusIds::BAD_REQUEST, "Invalid checksum completion");
            }
            if (req.HasBytesProcessed()) {
                auto& meta = *op.MutableChecksum();
                meta.set_bytes_processed(Max(meta.bytes_processed(), req.GetBytesProcessed()));
            }
            if (req.HasStatus()) {
                *op.MutableIssues() = req.GetIssues();
                if (req.GetStatus() == Ydb::StatusIds::SUCCESS) {
                    *op.MutableResult() = req.GetResult();
                }
                Finish(*stored, req.GetStatus(), now, db);
                if (Request->Sender == ActorIdFromProto(stored->GetWorker())) {
                    Reply.Reset(); // Finish already replies to the original worker.
                    return;
                }
            } else {
                Self->PersistChecksumOperation(*stored, now + TEvChecksum::WorkerLease, db);
            }
            *Reply->Record.MutableOperation() = op;
        }

        void Recover(NKikimrChecksum::TStoredOperation& stored, ui32 preferredNode, NIceDb::TNiceDb& db, TInstant now) {
            const auto domain = TPathId::FromProto(stored.GetDomainPathId());
            if (!Self->PathsById.contains(domain)) {
                AddError(stored.MutableOperation()->MutableIssues(), "Checksum database no longer exists");
                return Finish(stored, Ydb::StatusIds::SCHEME_ERROR, now, db);
            }
            if (!stored.GetRecoveryCookie()) {
                stored.SetRecoveryCookie(TAppData::RandomProvider->GenRand64() | 1);
            }
            auto ev = MakeHolder<TEvChecksum::TEvRecoverRequest>();
            auto& record = ev->Record;
            const auto& op = stored.GetOperation();
            record.SetSchemeShardId(Self->TabletID());
            record.SetDatabaseName(TPath::Init(domain, Self).PathString());
            record.SetOperationId(op.GetOperationId());
            record.SetOwnerSID(stored.GetOwnerSID());
            record.SetCancelRequested(op.GetCancelRequested());
            record.SetRecoveryCookie(stored.GetRecoveryCookie());
            if (preferredNode) {
                Notifications.emplace_back(NKqp::MakeKqpProxyID(preferredNode), std::move(ev));
            } else {
                Lookups.emplace_back(MakeTenantNodeEnumerationPath(stored.GetTenantName()), std::move(ev));
            }
            Self->PersistChecksumOperation(stored, now + TEvChecksum::WorkerLease, db);
        }

        void Manage(const NKikimrChecksum::TOperationRequest& req, NIceDb::TNiceDb& db, TInstant now) {
            const auto database = TPath::Resolve(req.GetDatabaseName(), Self);
            if (database.IsResolved() && database->IsExternalSubDomainRoot() && !Self->IsRootPathId(database->PathId)) {
                return Error(Ydb::StatusIds::UNAVAILABLE, "Checksum operations have moved to the tenant SchemeShard");
            }
            NACLibProto::TUserToken userToken;
            if (!userToken.ParseFromString(req.GetUserToken())) {
                return Error(Ydb::StatusIds::BAD_REQUEST, "Invalid checksum operation user token");
            }
            const NACLib::TUserToken token(std::move(userToken));
            std::optional<TString> ownerSID;
            const auto* appData = AppData();
            const bool clusterAdmin = !appData->AdministrationAllowedSIDs.empty() && IsAdministrator(appData, &token);
            if (!clusterAdmin && !(database.IsResolved() && IsDatabaseAdministrator(&token, database.Base()->Owner))) {
                ownerSID = token.GetUserSID();
            }
            if (req.GetAction() == TEvChecksum::TOperationRequest::LIST) {
                return List(req, database, ownerSID);
            }
            auto* stored = Self->ChecksumOperations.FindPtr(req.GetOperationId());
            if (!stored || !Matches(*stored, database, ownerSID)) {
                return Error(Ydb::StatusIds::NOT_FOUND, "Checksum operation not found");
            }
            auto& op = *stored->MutableOperation();
            switch (req.GetAction()) {
                case TEvChecksum::TOperationRequest::GET:
                    *Reply->Record.MutableOperation() = op;
                    break;
                case TEvChecksum::TOperationRequest::CANCEL:
                    if (!op.HasEndTimeUs() && !op.GetCancelRequested()) {
                        op.SetCancelRequested(true);
                        NotifyWorker(*stored);
                        Recover(*stored, Request->Sender.NodeId(), db, now);
                    }
                    break;
                case TEvChecksum::TOperationRequest::FORGET:
                    if (!op.HasEndTimeUs()) {
                        return Error(Ydb::StatusIds::PRECONDITION_FAILED, "A running checksum operation cannot be forgotten");
                    }
                    if (const auto deadline = TULID(req.GetOperationId()).GetTime() + TEvChecksum::WorkerLease; deadline > now) {
                        // Keep the ID and its domain until an outstanding registration can no longer be accepted.
                        stored->ClearWorker();
                        stored->ClearOwnerSID();
                        op.Clear();
                        op.SetOperationId(req.GetOperationId());
                        op.SetEndTimeUs(now.MicroSeconds());
                        Self->PersistChecksumOperation(*stored, deadline, db);
                    } else {
                        Self->ForgetChecksumOperation(req.GetOperationId(), db);
                    }
                    break;
                default:
                    return Error(Ydb::StatusIds::BAD_REQUEST, "Invalid checksum operation action");
            }
        }

        void List(const NKikimrChecksum::TOperationRequest& req, const TPath& database, const std::optional<TString>& ownerSID) {
            auto it = Self->ChecksumOperations.begin();
            if (!req.GetPageToken().empty()) {
                TULID cursor;
                if (!cursor.ParseString(req.GetPageToken())) {
                    return Error(Ydb::StatusIds::BAD_REQUEST, "Invalid checksum operation page token");
                }
                it = Self->ChecksumOperations.upper_bound(cursor.ToBinary());
            }
            const auto size = std::min<ui64>(req.GetPageSize() ? req.GetPageSize() : 10, 100);
            for (; it != Self->ChecksumOperations.end(); ++it) {
                if (!Matches(it->second, database, ownerSID)) {
                    continue;
                }
                if (static_cast<ui64>(Reply->Record.EntriesSize()) == size) {
                    const auto& last = Reply->Record.GetEntries(Reply->Record.EntriesSize() - 1);
                    Reply->Record.SetNextPageToken(TULID(last.GetOperationId()).ToString());
                    break;
                }
                *Reply->Record.AddEntries() = it->second.GetOperation();
            }
        }

        void Expire(NIceDb::TNiceDb& db, TInstant now) {
            for (ui32 count = 0; count < ExpiryBatchSize && !Self->ChecksumDeadlines.empty(); ++count) {
                if (Self->ChecksumDeadlines.begin()->first > now.MicroSeconds()) {
                    break;
                }
                const TString id = Self->ChecksumDeadlines.begin()->second;
                auto& stored = Self->ChecksumOperations.at(id);
                if (stored.GetOperation().HasEndTimeUs()) {
                    Self->ForgetChecksumOperation(id, db);
                } else {
                    const ui32 node = stored.HasRecoveryCookie() ? 0 : ActorIdFromProto(stored.GetWorker()).NodeId();
                    Recover(stored, node, db, now);
                }
            }
        }

        void DoExecute(TTransactionContext& txc, const TActorContext& ctx) override {
            NIceDb::TNiceDb db(txc.DB);
            const auto now = ctx.Now();
            if (!Request) {
                return Expire(db, now);
            }
            Reply = MakeHolder<TEvChecksum::TEvResponse>();
            Reply->Record.SetStatus(Ydb::StatusIds::SUCCESS);
            switch (Request->GetTypeRewrite()) {
                case TEvChecksum::EvStartRequest:
                    return Start(Request->Get<TEvChecksum::TEvStartRequest>()->Record, db, now);
                case TEvChecksum::EvUpdateRequest:
                    return Update(Request->Get<TEvChecksum::TEvUpdateRequest>()->Record, db, now);
                case TEvChecksum::EvOperationRequest:
                    return Manage(Request->Get<TEvChecksum::TEvOperationRequest>()->Record, db, now);
                default:
                    Y_ABORT("Unexpected checksum event");
            }
        }

        void DoComplete(const TActorContext& ctx) override {
            for (auto& [recipient, ev] : Notifications) {
                ctx.Send(recipient, ev.Release());
            }
            for (auto& [boardPath, ev] : Lookups) {
                auto& batch = Self->ChecksumNodeLookups[boardPath];
                if (batch.empty()) {
                    ctx.Register(CreateBoardLookupActor(boardPath, Self->SelfId(), EBoardLookupMode::Majority));
                }
                batch.emplace_back(std::move(ev));
            }
            if (Reply) {
                ctx.Send(Request->Sender, Reply.Release());
            }
            Self->ScheduleChecksumExpiry(ctx);
        }

        IEventHandle::TPtr Request;
        THolder<TEvChecksum::TEvResponse> Reply;
        TVector<std::pair<TActorId, THolder<IEventBase>>> Notifications;
        TVector<std::pair<TString, THolder<TEvChecksum::TEvRecoverRequest>>> Lookups;
    };

    void TSchemeShard::Handle(TEvStateStorage::TEvBoardInfo::TPtr& ev, const TActorContext& ctx) {
        const auto& info = *ev->Get();
        auto it = ChecksumNodeLookups.find(info.Path);
        if (it == ChecksumNodeLookups.end()) {
            return;
        }
        if (info.Status == TEvStateStorage::TEvBoardInfo::EStatus::Ok && !info.InfoEntries.empty()) {
            const auto offset = TAppData::RandomProvider->GenRand64() % info.InfoEntries.size();
            const auto node = std::next(info.InfoEntries.begin(), offset)->first.NodeId();
            for (auto& request : it->second) {
                ctx.Send(NKqp::MakeKqpProxyID(node), request.Release());
            }
        }
        ChecksumNodeLookups.erase(it);
    }

    void TSchemeShard::Handle(TEvChecksum::TEvExpire::TPtr& ev, const TActorContext& ctx) {
        if (ev->Get()->Deadline == ChecksumExpiryScheduledAt) {
            ChecksumExpiryScheduledAt = {};
            Execute(new TTxChecksum(this), ctx);
        }
    }

    void TSchemeShard::Handle(TEvChecksum::TEvStartRequest::TPtr& ev, const TActorContext& ctx) {
        Execute(new TTxChecksum(this, ev.Release()), ctx);
    }

    void TSchemeShard::Handle(TEvChecksum::TEvUpdateRequest::TPtr& ev, const TActorContext& ctx) {
        Execute(new TTxChecksum(this, ev.Release()), ctx);
    }

    void TSchemeShard::Handle(TEvChecksum::TEvOperationRequest::TPtr& ev, const TActorContext& ctx) {
        Execute(new TTxChecksum(this, ev.Release()), ctx);
    }

} // namespace NKikimr::NSchemeShard
