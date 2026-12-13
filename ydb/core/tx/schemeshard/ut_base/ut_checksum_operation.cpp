#include <ydb/core/base/statestorage.h>
#include <ydb/core/kqp/common/simple/services.h>
#include <ydb/core/tx/schemeshard/schemeshard_checksum.h>
#include <ydb/core/tx/schemeshard/ut_helpers/helpers.h>
#include <ydb/core/util/ulid.h>
#include <ydb/library/aclib/aclib.h>

namespace NKikimr::NSchemeShard {

    using namespace NSchemeShardUT_Private;

    namespace {

        struct TChecksumEnv {
            TTestBasicRuntime Runtime;
            TTestEnv Env{Runtime};
            TActorId Worker = Runtime.AllocateEdgeActor();
            TActorId Client = Runtime.AllocateEdgeActor();
            TActorId Kqp = Runtime.AllocateEdgeActor();
            TString Database = "/MyRoot";
            ui64 SchemeShard = TTestTxConfig::SchemeShard;
            const TString Owner = "reader";
            const TString UserToken = NACLib::TUserToken(Owner, {"readers"}).SerializeAsString();

            explicit TChecksumEnv(ui32 nodes = 1)
                : Runtime(nodes)
            {
                Runtime.RegisterService(NKqp::MakeKqpProxyID(Runtime.GetNodeId()), Kqp);
                NACLib::TDiffACL acl;
                acl.AddAccess(NACLib::EAccessType::Allow, NACLib::SelectRow | NACLib::ConnectDatabase, "readers");
                TestModifyACL(Runtime, 99, "/", "MyRoot", acl.SerializeAsString(), "");
                Env.TestWaitNotification(Runtime, 99);
                TestCreateTable(Runtime, 100, Database, R"(
            Name: "Table"
            Columns { Name: "key", Type: "Uint64" }
            KeyColumnNames: ["key"]
        )");
                Env.TestWaitNotification(Runtime, 100);
            }

            TString Id(ui64 suffix) {
                auto id = TULID::Min();
                id.SetTimeMs(Runtime.GetCurrentTime().MilliSeconds());
                id.SetRandomLo(suffix);
                return id.ToBinary();
            }

            NKikimrChecksum::TResponse Send(const TActorId& sender, THolder<IEventBase> request) {
                Runtime.SendToPipe(SchemeShard, sender, request.Release(), 0, GetPipeConfigWithRetries());
                return Runtime.GrabEdgeEventRethrow<TEvChecksum::TEvResponse>(sender)->Get()->Record;
            }

            THolder<TEvChecksum::TEvStartRequest> MakeStart(const TString& id, const TString& owner) {
                auto request = MakeHolder<TEvChecksum::TEvStartRequest>();
                auto& r = request->Record;
                r.SetOperationId(id);
                r.SetDatabaseName(Database);
                r.SetUserToken(NACLib::TUserToken(owner, {"readers"}).SerializeAsString());
                r.SetPath(Database + "/Table");
                r.SetAlgorithm("CityHash64");
                return request;
            }

            NKikimrChecksum::TResponse Start(const TString& id, const TString& owner) {
                return Send(Worker, MakeStart(id, owner));
            }

            THolder<TEvChecksum::TEvUpdateRequest> Update(const TString& id) {
                auto request = MakeHolder<TEvChecksum::TEvUpdateRequest>();
                request->Record.SetOperationId(id);
                return request;
            }

            template <typename... TArgs>
            NKikimrChecksum::TResponse Manage(TArgs&&... args) {
                return Send(Client, MakeHolder<TEvChecksum::TEvOperationRequest>(std::forward<TArgs>(args)...));
            }

            NKikimrChecksum::TResponse Get(const TString& id) {
                return Manage(TEvChecksum::TOperationRequest::GET, Database, UserToken, id);
            }

            NKikimrChecksum::TResponse List(const TString& token = {}) {
                return Manage(Database, UserToken, 1, token);
            }
        };

    } // namespace

    Y_UNIT_TEST_SUITE(TSchemeShardChecksumOperations) {
        Y_UNIT_TEST(WorkerCanReconnectAndRetryCompletion) {
            TChecksumEnv env;
            const auto id = env.Id(1);
            const auto start = env.Start(id, env.Owner);
            UNIT_ASSERT_VALUES_EQUAL(start.GetStatus(), Ydb::StatusIds::SUCCESS);
            UNIT_ASSERT(!start.GetOperation().HasEndTimeUs());
            auto progress = env.Update(id);
            progress->Record.SetBytesProcessed(1024);
            UNIT_ASSERT_VALUES_EQUAL(env.Send(env.Worker, std::move(progress)).GetStatus(), Ydb::StatusIds::SUCCESS);
            UNIT_ASSERT_VALUES_EQUAL(env.Send(env.Client, env.Update(id)).GetStatus(), Ydb::StatusIds::NOT_FOUND);

            RebootTablet(env.Runtime, env.SchemeShard, env.Client);
            const auto resumed = env.Start(id, env.Owner);
            UNIT_ASSERT_VALUES_EQUAL(resumed.GetOperation().GetOperationId(), id);
            UNIT_ASSERT(!resumed.GetOperation().HasEndTimeUs());
            UNIT_ASSERT_VALUES_EQUAL(resumed.GetOperation().GetChecksum().bytes_processed(), 1024u);

            auto finish = env.Update(id);
            finish->Record.SetStatus(Ydb::StatusIds::SUCCESS);
            finish->Record.SetBytesProcessed(3);
            finish->Record.MutableResult()->set_count(12);
            finish->Record.MutableResult()->set_hash("000000000000000F");
            UNIT_ASSERT_VALUES_EQUAL(env.Send(env.Worker, std::move(finish)).GetOperation().GetStatus(), Ydb::StatusIds::SUCCESS);
            RebootTablet(env.Runtime, env.SchemeShard, env.Client);
            auto retry = env.Update(id);
            retry->Record.SetStatus(Ydb::StatusIds::CANCELLED);
            const auto op = env.Send(env.Worker, std::move(retry)).GetOperation();
            UNIT_ASSERT_VALUES_EQUAL(op.GetStatus(), Ydb::StatusIds::SUCCESS);
            UNIT_ASSERT_VALUES_EQUAL(op.GetResult().count(), 12u);
            UNIT_ASSERT_VALUES_EQUAL(op.GetResult().hash(), "000000000000000F");
            UNIT_ASSERT_VALUES_EQUAL(op.GetChecksum().bytes_processed(), 1024u);
            UNIT_ASSERT(op.HasEndTimeUs());
        }

        Y_UNIT_TEST(AccessPaginationAndCancellation) {
            TChecksumEnv env;
            const auto a = env.Id(1);
            const auto b = env.Id(2);
            const auto c = env.Id(3);
            env.Send(env.Runtime.AllocateEdgeActor(), env.MakeStart(a, env.Owner));
            env.Send(env.Runtime.AllocateEdgeActor(), env.MakeStart(b, "another reader"));
            env.Start(c, env.Owner);
            UNIT_ASSERT_VALUES_EQUAL(env.Get(b).GetStatus(), Ydb::StatusIds::NOT_FOUND);
            const TString databaseOwner = NACLib::TUserToken(BUILTIN_ACL_ROOT, {}).SerializeAsString();
            UNIT_ASSERT_VALUES_EQUAL(env.Manage(TEvChecksum::TOperationRequest::GET, env.Database, databaseOwner, b).GetStatus(), Ydb::StatusIds::SUCCESS);
            UNIT_ASSERT_VALUES_EQUAL(env.Manage(TEvChecksum::TOperationRequest::GET, "/Other", databaseOwner, b).GetStatus(), Ydb::StatusIds::NOT_FOUND);
            const TString admin = NACLib::TUserToken("operator", {"operators"}).SerializeAsString();
            UNIT_ASSERT_VALUES_EQUAL(env.Manage(env.Database, admin, 10, "").EntriesSize(), 0);
            env.Runtime.GetAppData().AdministrationAllowedSIDs = {"operators"};
            auto adminList = env.Manage(env.Database, admin, 10, "");
            UNIT_ASSERT_VALUES_EQUAL(adminList.EntriesSize(), 3);
            auto wrongDb = env.Manage(TEvChecksum::TOperationRequest::GET, "/Other", env.UserToken, c);
            UNIT_ASSERT_VALUES_EQUAL(wrongDb.GetStatus(), Ydb::StatusIds::NOT_FOUND);
            const auto first = env.List();
            UNIT_ASSERT_VALUES_EQUAL(first.EntriesSize(), 1);
            UNIT_ASSERT_VALUES_EQUAL(first.GetEntries(0).GetOperationId(), c);
            UNIT_ASSERT(first.HasNextPageToken());
            const auto next = env.List(first.GetNextPageToken());
            UNIT_ASSERT_VALUES_EQUAL(next.EntriesSize(), 1);
            UNIT_ASSERT_VALUES_EQUAL(next.GetEntries(0).GetOperationId(), a);
            UNIT_ASSERT(!next.HasNextPageToken());
            UNIT_ASSERT_VALUES_EQUAL(env.List("invalid").GetStatus(), Ydb::StatusIds::BAD_REQUEST);
            auto forget = [&] {
                return env.Manage(TEvChecksum::TOperationRequest::FORGET, env.Database, env.UserToken, c);
            };
            UNIT_ASSERT_VALUES_EQUAL(forget().GetStatus(), Ydb::StatusIds::PRECONDITION_FAILED);
            auto cancel = [&] {
                return env.Manage(TEvChecksum::TOperationRequest::CANCEL, env.Database, env.UserToken, c);
            };
            UNIT_ASSERT_VALUES_EQUAL(cancel().GetStatus(), Ydb::StatusIds::SUCCESS);
            const auto notification = env.Runtime.GrabEdgeEventRethrow<TEvChecksum::TEvResponse>(env.Worker);
            UNIT_ASSERT_VALUES_EQUAL(notification->Get()->Record.GetOperation().GetOperationId(), c);
            UNIT_ASSERT(notification->Get()->Record.GetOperation().GetCancelRequested());
            UNIT_ASSERT(!notification->Get()->Record.GetOperation().HasEndTimeUs());
            const auto nativeCancel = env.Runtime.GrabEdgeEventRethrow<TEvChecksum::TEvRecoverRequest>(env.Kqp);
            UNIT_ASSERT(nativeCancel->Get()->Record.GetCancelRequested());
            auto cancelled = env.Update(c);
            cancelled->Record.SetRecoveryCookie(nativeCancel->Get()->Record.GetRecoveryCookie());
            cancelled->Record.SetStatus(Ydb::StatusIds::CANCELLED);
            UNIT_ASSERT_VALUES_EQUAL(env.Send(env.Kqp, std::move(cancelled)).GetOperation().GetStatus(), Ydb::StatusIds::CANCELLED);
            env.Runtime.GrabEdgeEventRethrow<TEvChecksum::TEvResponse>(env.Worker);
            UNIT_ASSERT_VALUES_EQUAL(cancel().GetStatus(), Ydb::StatusIds::SUCCESS);
            auto late = env.Update(c);
            late->Record.SetStatus(Ydb::StatusIds::SUCCESS);
            late->Record.MutableResult()->set_count(999);
            const auto stopped = env.Send(env.Worker, std::move(late)).GetOperation();
            UNIT_ASSERT_VALUES_EQUAL(stopped.GetStatus(), Ydb::StatusIds::CANCELLED);
            UNIT_ASSERT(!stopped.HasResult());
            UNIT_ASSERT_VALUES_EQUAL(forget().GetStatus(), Ydb::StatusIds::SUCCESS);
            UNIT_ASSERT_VALUES_EQUAL(env.Get(c).GetStatus(), Ydb::StatusIds::NOT_FOUND);
            UNIT_ASSERT_VALUES_EQUAL(env.Start(c, env.Owner).GetStatus(), Ydb::StatusIds::NOT_FOUND);
            env.Runtime.AdvanceCurrentTime(TDuration::Minutes(3));
            UNIT_ASSERT_VALUES_EQUAL(env.Start(c, env.Owner).GetStatus(), Ydb::StatusIds::NOT_FOUND);
        }

        Y_UNIT_TEST(StartsVirtualSystemTable) {
            TChecksumEnv env;
            auto request = env.MakeStart(env.Id(1), env.Owner);
            const auto path = env.Database + "/.sys/partition_stats";
            request->Record.SetPath(path);
            const auto result = env.Send(env.Worker, std::move(request));
            UNIT_ASSERT_VALUES_EQUAL(result.GetStatus(), Ydb::StatusIds::SUCCESS);
            UNIT_ASSERT_VALUES_EQUAL(result.GetOperation().GetChecksum().path(), path);
        }

        Y_UNIT_TEST(RejectsTableWithoutReadAccess) {
            TChecksumEnv env;
            NACLib::TDiffACL acl;
            acl.AddAccess(NACLib::EAccessType::Deny, NACLib::SelectRow, env.Owner);
            TestModifyACL(env.Runtime, 101, env.Database, "Table", acl.SerializeAsString(), "");
            env.Env.TestWaitNotification(env.Runtime, 101);
            UNIT_ASSERT_VALUES_EQUAL(env.Start(env.Id(1), env.Owner).GetStatus(), Ydb::StatusIds::SCHEME_ERROR);
            UNIT_ASSERT_VALUES_EQUAL(env.List().EntriesSize(), 0);
        }

        Y_UNIT_TEST(TenantUpgradeWaitsForActiveChecksumAndDropsHistory) {
            TChecksumEnv env;
            auto& runtime = env.Runtime;
            TestCreateSubDomain(runtime, 101, "/MyRoot", R"(Name: "Tenant")");
            TestAlterSubDomain(runtime, 102, "/MyRoot", R"(
                Name: "Tenant" PlanResolution: 50 Coordinators: 1 Mediators: 1 TimeCastBucketsPerMediator: 2
            )");
            env.Env.TestWaitNotification(runtime, 102);
            env.Database += "/Tenant";
            TestCreateTable(runtime, 103, env.Database, R"(
                Name: "Table" Columns { Name: "key" Type: "Uint64" } KeyColumnNames: ["key"]
            )");
            env.Env.TestWaitNotification(runtime, 103);
            const auto id = env.Id(1);
            UNIT_ASSERT_VALUES_EQUAL(env.Start(id, env.Owner).GetStatus(), Ydb::StatusIds::SUCCESS);
            TestUpgradeSubDomain(runtime, 104, "/MyRoot", "Tenant", {NKikimrScheme::StatusMultipleModifications});
            auto completed = env.Update(id);
            completed->Record.SetStatus(Ydb::StatusIds::SUCCESS);
            completed->Record.MutableResult()->set_count(17);
            UNIT_ASSERT_VALUES_EQUAL(env.Send(env.Worker, std::move(completed)).GetStatus(), Ydb::StatusIds::SUCCESS);
            TestUpgradeSubDomain(runtime, 105, "/MyRoot", "Tenant");
            env.Env.TestWaitNotification(runtime, 105);
            TestUpgradeSubDomainDecision(runtime, 106, "/MyRoot", "Tenant", NKikimrSchemeOp::TUpgradeSubDomain::Commit);
            env.Env.TestWaitNotification(runtime, 106);
            UNIT_ASSERT_VALUES_EQUAL(env.Start(id, env.Owner).GetStatus(), Ydb::StatusIds::UNAVAILABLE);
            TestDescribeResult(DescribePath(runtime, env.Database), {NLs::ExtractTenantSchemeshard(&env.SchemeShard)});
            const auto list = env.List();
            UNIT_ASSERT_VALUES_EQUAL(list.GetStatus(), Ydb::StatusIds::SUCCESS);
            UNIT_ASSERT_VALUES_EQUAL(list.EntriesSize(), 0);
            UNIT_ASSERT_VALUES_EQUAL(env.Get(id).GetStatus(), Ydb::StatusIds::NOT_FOUND);
            UNIT_ASSERT_VALUES_EQUAL(env.Start(env.Id(2), env.Owner).GetStatus(), Ydb::StatusIds::SUCCESS);
        }

        Y_UNIT_TEST(RecoversNativeResultAfterObserverLoss) {
            TChecksumEnv env(2);
            const auto replacement = env.Runtime.AllocateEdgeActor(1);
            env.Runtime.RegisterService(NKqp::MakeKqpProxyID(env.Runtime.GetNodeId(1)), replacement, 1);
            env.Runtime.Register(CreateBoardPublishActor(MakeTenantNodeEnumerationPath(env.Database), {}, replacement, 0, true), 1);
            const auto id = env.Id(1);
            env.Start(id, env.Owner);
            env.Runtime.AdvanceCurrentTime(TEvChecksum::HeartbeatInterval);
            env.Send(env.Worker, env.Update(id));
            env.Runtime.AdvanceCurrentTime(TEvChecksum::WorkerLease - TEvChecksum::HeartbeatInterval);
            RebootTablet(env.Runtime, env.SchemeShard, env.Client);
            UNIT_ASSERT(!env.Get(id).GetOperation().HasEndTimeUs());
            env.Runtime.AdvanceCurrentTime(TEvChecksum::HeartbeatInterval + TDuration::Seconds(1));
            RebootTablet(env.Runtime, env.SchemeShard, env.Client);
            const auto probe = env.Runtime.GrabEdgeEventRethrow<TEvChecksum::TEvRecoverRequest>(env.Kqp);
            UNIT_ASSERT_VALUES_EQUAL(probe->Get()->Record.GetOperationId(), id);
            UNIT_ASSERT_VALUES_EQUAL(probe->Get()->Record.GetOwnerSID(), env.Owner);
            UNIT_ASSERT(!env.Get(id).GetOperation().HasEndTimeUs());

            // The original compute node never answers. On its next check the tablet discovers another tenant node.
            env.Runtime.AdvanceCurrentTime(TEvChecksum::WorkerLease + TDuration::Seconds(1));
            RebootTablet(env.Runtime, env.SchemeShard, env.Client);
            const auto fallback = env.Runtime.GrabEdgeEventRethrow<TEvChecksum::TEvRecoverRequest>(replacement);
            UNIT_ASSERT_VALUES_EQUAL(fallback->Get()->Record.GetOperationId(), id);
            auto recovered = env.Update(id);
            recovered->Record.SetRecoveryCookie(fallback->Get()->Record.GetRecoveryCookie());
            recovered->Record.SetStatus(Ydb::StatusIds::SUCCESS);
            recovered->Record.MutableResult()->set_count(17);
            UNIT_ASSERT_VALUES_EQUAL(env.Send(env.Client, std::move(recovered)).GetOperation().GetStatus(), Ydb::StatusIds::SUCCESS);
            const auto saved = env.Runtime.GrabEdgeEventRethrow<TEvChecksum::TEvResponse>(env.Worker);
            UNIT_ASSERT_VALUES_EQUAL(saved->Get()->Record.GetOperation().GetResult().count(), 17u);
            UNIT_ASSERT_VALUES_EQUAL(env.Get(id).GetOperation().GetResult().count(), 17u);

            env.Runtime.AdvanceCurrentTime(TDuration::Days(7) + TDuration::Seconds(1));
            RebootTablet(env.Runtime, TTestTxConfig::SchemeShard, env.Client);
            env.Runtime.SimulateSleep(TDuration::Seconds(1));
            UNIT_ASSERT_VALUES_EQUAL(env.Get(id).GetStatus(), Ydb::StatusIds::NOT_FOUND);
        }
    } // Y_UNIT_TEST_SUITE(TSchemeShardChecksumOperations)

} // namespace NKikimr::NSchemeShard
