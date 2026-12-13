#include "digest_test_common.h"

#include <ydb/core/base/request_types.h>
#include <ydb/core/kqp/common/events/events.h>
#include <ydb/core/kqp/common/simple/services.h>
#include <ydb/core/kqp/node_service/kqp_node_service.h>
#include <ydb/core/kqp/script_executions/common/kqp_script_executions.h>
#include <ydb/core/sys_view/common/events.h>
#include <ydb/core/testlib/actors/block_events.h>
#include <ydb/core/testlib/tablet_helpers/runtime.h>
#include <ydb/core/tx/datashard/datashard.h>
#include <ydb/core/tx/schemeshard/schemeshard_checksum.h>

#include <ydb/public/api/protos/ydb_query_stats.pb.h>
#include <ydb/public/sdk/cpp/include/ydb-cpp-sdk/client/arrow/accessor.h>
#include <ydb/public/sdk/cpp/include/ydb-cpp-sdk/client/operation/operation.h>
#include <ydb/public/sdk/cpp/include/ydb-cpp-sdk/client/proto/accessor.h>
#include <ydb/public/sdk/cpp/include/ydb-cpp-sdk/client/topic/client.h>
#include <ydb/services/workload_manager/events.h>

#include <openssl/sha.h>
#include <util/digest/city.h>
#include <util/generic/algorithm.h>
#include <util/string/hex.h>

namespace NKikimr::NKqp {
namespace {

using namespace NYdb;
using namespace NYdb::NTable;
using namespace NDigestTest;
namespace NDigest = NYql::NDigest;

void AddPickle(NDigest::TState& state, TStringBuf pickle) {
    switch (state.GetAlgorithm()) {
        case NDigest::EAlgorithm::CityHash64:
            state.AddHash(NDigest::TWords{CityHash64(pickle.data(), pickle.size())});
            break;
        case NDigest::EAlgorithm::CityHash128: {
            const auto hash = CityHash128(pickle.data(), pickle.size());
            state.AddHash(NDigest::TWords{hash.first, hash.second});
            break;
        }
        case NDigest::EAlgorithm::Sha256: {
            unsigned char hash[SHA256_DIGEST_LENGTH];
            SHA256(reinterpret_cast<const unsigned char*>(pickle.data()), pickle.size(), hash);
            state.AddHash(TStringBuf(reinterpret_cast<const char*>(hash), sizeof(hash)));
            break;
        }
    }
}

NDigest::TState ExpectedDigest(NDigest::EAlgorithm algorithm, bool range = false) {
    NDigest::TState state(algorithm);
    // Fixed StablePickle(TableRow()) outputs for the three fixture rows.
    if (!range) {
        AddPickle(state, HexDecode("0d0002066f6e65"));
    }
    AddPickle(state, HexDecode("07020116"));
    if (!range) {
        AddPickle(state, HexDecode("08000000002a0a7468726565"));
    }
    return state;
}

void PrepareTables(TSession& session) {
    auto result = session.ExecuteSchemeQuery(R"(
        CREATE TABLE digest_a (key Uint64 NOT NULL, value Utf8, PRIMARY KEY (key))
            WITH (PARTITION_AT_KEYS = (10, 20));
        CREATE TABLE digest_b (value Utf8, key Uint64 NOT NULL, PRIMARY KEY (key));
        CREATE TABLE digest_empty (key Uint64 NOT NULL, value Utf8, PRIMARY KEY (key));
    )").GetValueSync();
    UNIT_ASSERT_C(result.IsSuccess(), result.GetIssues().ToString());
    auto data = session.ExecuteDataQuery(R"(
        UPSERT INTO digest_a (key, value) VALUES (1, "one"u), (11, NULL), (21, "three"u);
        UPSERT INTO digest_b (value, key) VALUES ("three"u, 21), (NULL, 11), ("one"u, 1);
    )", TTxControl::BeginTx().CommitTx()).GetValueSync();
    UNIT_ASSERT_C(data.IsSuccess(), data.GetIssues().ToString());
}

TString DigestExpression(TStringBuf row, TStringBuf algorithm) {
    return TStringBuilder() << "AGGREGATE_BY(" << row << ", $DigestFactory(\"" << algorithm << "\"))";
}

TDataQueryResult QueryDigest(TSession& session, TStringBuf table, TStringBuf algorithm, TStringBuf where = {}) {
    auto result = session.ExecuteDataQuery(
        TStringBuilder() << DigestFactorySql()
                         << "SELECT " << DigestExpression("TableRow()", algorithm)
                         << " AS digest FROM " << table << " " << where << ";",
        TTxControl::BeginTx(TTxSettings::SnapshotRO()).CommitTx()).GetValueSync();
    UNIT_ASSERT_C(result.IsSuccess(), result.GetIssues().ToString());
    return result;
}

TString ChecksumStatement(TStringBuf table, TStringBuf algorithm = {}) {
    TStringBuilder query;
    query << "CHECKSUM TABLE " << table;
    if (algorithm) {
        query << " WITH (ALGORITHM = \"" << algorithm << "\")";
    }
    return query << ";";
}

TDataQueryResult QueryChecksum(TSession& session, TStringBuf table,
                               TStringBuf algorithm = {},
                               TStringBuf prefix = {}) {
    auto result =
        session
            .ExecuteDataQuery(
                TStringBuilder() << prefix << ChecksumStatement(table, algorithm),
                TTxControl::BeginTx(TTxSettings::SnapshotRO()).CommitTx())
            .GetValueSync();
    UNIT_ASSERT_C(result.IsSuccess(), result.GetIssues().ToString());
    UNIT_ASSERT_VALUES_EQUAL(result.GetResultSets().size(), 1);
    return result;
}

void AssertOperationDigest(const TChecksumOperation& op, const TDigestResult& expected) {
    UNIT_ASSERT_C(op.Ready(), op.Id().ToString());
    UNIT_ASSERT_C(op.Status().IsSuccess(), op.Status().GetIssues().ToString());
    UNIT_ASSERT_VALUES_EQUAL(op.Metadata().Algorithm, expected.Algorithm);
    UNIT_ASSERT(op.Result());
    UNIT_ASSERT_VALUES_EQUAL(op.Result()->Algorithm, expected.Algorithm);
    UNIT_ASSERT_VALUES_EQUAL(op.Result()->Version, expected.Version);
    UNIT_ASSERT_VALUES_EQUAL(op.Result()->Count, expected.Count);
    UNIT_ASSERT_VALUES_EQUAL(op.Result()->Hash, expected.Hash);
}

TBlockEvents<TEvDataShard::TEvRead> BlockDigestReads(TTestActorRuntime& runtime) {
    const auto table = Navigate(runtime, runtime.AllocateEdgeActor(), "/Root/digest_a", NSchemeCache::TSchemeCacheNavigate::EOp::OpTable);
    return {runtime, [pathId = table->ResultSet.at(0).TableId.PathId](const auto& ev) {
        const auto& id = ev->Get()->Record.GetTableId();
        return id.GetOwnerId() == pathId.OwnerId && id.GetTableId() == pathId.LocalPathId;
    }};
}

TChecksumOperation WaitForChecksum(TTestActorRuntime& runtime, NOperation::TOperationClient& operations,
                                   const TOperation::TOperationId& id) {
    const auto deadline = runtime.GetCurrentTime() + TDuration::Minutes(1);
    for (;;) {
        auto operation = runtime.WaitFuture(operations.Get<TChecksumOperation>(id));
        if (operation.HasMetadata() && operation.Ready()) {
            return operation;
        }
        UNIT_ASSERT_C(operation.HasMetadata() || operation.Status().GetStatus() == EStatus::UNAVAILABLE,
            operation.Status().GetIssues().ToString());
        UNIT_ASSERT_C(runtime.GetCurrentTime() < deadline, "Checksum did not finish");
        runtime.SimulateSleep(TDuration::Seconds(1));
    }
}

} // namespace

Y_UNIT_TEST_SUITE(Digest) {
    Y_UNIT_TEST(AlgorithmsPartitionsAndRanges) {
        TKikimrRunner kikimr(ChecksumTableSettings());
        auto session = kikimr.GetTableClient().CreateSession().GetValueSync().GetSession();
        PrepareTables(session);
        for (auto algorithm : {NDigest::EAlgorithm::CityHash64, NDigest::EAlgorithm::CityHash128, NDigest::EAlgorithm::Sha256}) {
            const auto name = NDigest::GetAlgorithmName(algorithm);
            const auto expected = ExpectedDigest(algorithm);
            for (TStringBuf table : {"digest_a", "digest_b"}) {
                const auto result = QueryDigest(session, table, name);
                AssertDigest(ReadDigest(result.GetResultSet(0)), expected);
            }
            const auto range = QueryDigest(session, "digest_a", name, "WHERE key >= 10 AND key < 20");
            AssertDigest(ReadDigest(range.GetResultSet(0)), ExpectedDigest(algorithm, true));
            const auto empty = QueryDigest(session, "digest_empty", name);
            AssertDigest(ReadDigest(empty.GetResultSet(0)), NDigest::TState(algorithm));
            const auto filtered = QueryDigest(session, "digest_a", name, "WHERE key < 0");
            AssertDigest(ReadDigest(filtered.GetResultSet(0)), NDigest::TState(algorithm));
        }
    }

    Y_UNIT_TEST(GroupedDigestsKeepIndependentStates) {
        TKikimrRunner kikimr(ChecksumTableSettings());
        auto session = kikimr.GetTableClient().CreateSession().GetValueSync().GetSession();
        PrepareTables(session);
        // Independent StablePickle(AsStruct(x AS x)) fixtures for x = 1, 11, 21.
        const TStringBuf pickles[] = {"0302", "0316", "032a"};
        for (auto algorithm : {NDigest::EAlgorithm::CityHash64, NDigest::EAlgorithm::CityHash128, NDigest::EAlgorithm::Sha256}) {
            for (bool constant : {false, true}) {
                const auto expression = DigestExpression(
                    constant ? "AsStruct(1ul AS x)" : "AsStruct(x AS x)", NDigest::GetAlgorithmName(algorithm));
                const TString query = TStringBuilder()
                                      << DigestFactorySql()
                                      << "$rows = (SELECT key AS x FROM digest_a);\n"
                                      << "SELECT g, COUNT(*) AS n, " << expression
                                      << " AS digest FROM $rows GROUP BY x > 1ul AS g;";
                const auto result = session.ExecuteDataQuery(query, TTxControl::BeginTx().CommitTx()).GetValueSync();
                UNIT_ASSERT_C(result.IsSuccess(), result.GetIssues().ToString());
                TResultSetParser rows(result.GetResultSet(0));
                size_t groups = 0;
                while (rows.TryNextRow()) {
                    const bool group = rows.ColumnParser("g").GetBool();
                    UNIT_ASSERT_VALUES_EQUAL(rows.ColumnParser("n").GetUint64(), group ? 2 : 1);
                    NDigest::TState expected(algorithm);
                    for (size_t i = 0; i < 3; ++i) {
                        if ((i > 0) == group) {
                            AddPickle(expected, HexDecode(pickles[constant ? 0 : i]));
                        }
                    }
                    AssertDigest(ReadDigest(rows.ColumnParser("digest")), expected);
                    ++groups;
                }
                UNIT_ASSERT_VALUES_EQUAL(groups, 2);
            }
        }
    }

    Y_UNIT_TEST(EmptyInputStillValidatesAlgorithm) {
        TKikimrRunner kikimr(ChecksumTableSettings());
        auto session = kikimr.GetTableClient().CreateSession().GetValueSync().GetSession();
        PrepareTables(session);
        const auto result = session.ExecuteDataQuery(
            TStringBuilder() << DigestFactorySql()
                             << "SELECT AGGREGATE_BY(TableRow(), $DigestFactory(\"Sha512\")) FROM digest_empty;",
            TTxControl::BeginTx().CommitTx()).GetValueSync();
        UNIT_ASSERT(!result.IsSuccess());
        UNIT_ASSERT_STRING_CONTAINS(result.GetIssues().ToString(), "Unsupported Digest algorithm");
    }

    Y_UNIT_TEST(SnapshotRemainsStableAcrossWrites) {
        TKikimrRunner kikimr(ChecksumTableSettings());
        auto session = kikimr.GetTableClient().CreateSession().GetValueSync().GetSession();
        PrepareTables(session);
        const TString query = TStringBuilder() << DigestFactorySql()
                                              << "SELECT AGGREGATE_BY(TableRow(), $DigestFactory(\"Sha256\")) FROM digest_a;";
        auto first = session.ExecuteDataQuery(query, TTxControl::BeginTx(TTxSettings::SnapshotRO())).GetValueSync();
        UNIT_ASSERT_C(first.IsSuccess(), first.GetIssues().ToString());
        const auto transaction = first.GetTransaction();
        UNIT_ASSERT(transaction);
        auto write = session.ExecuteDataQuery(
            "UPSERT INTO digest_a (key, value) VALUES (1, \"changed\"u);", TTxControl::BeginTx().CommitTx()).GetValueSync();
        UNIT_ASSERT_C(write.IsSuccess(), write.GetIssues().ToString());
        auto second = session.ExecuteDataQuery(query, TTxControl::Tx(*transaction).CommitTx()).GetValueSync();
        UNIT_ASSERT_C(second.IsSuccess(), second.GetIssues().ToString());
        AssertDigest(ReadDigest(first.GetResultSet(0)), ExpectedDigest(NDigest::EAlgorithm::Sha256));
        AssertDigest(ReadDigest(second.GetResultSet(0)), ExpectedDigest(NDigest::EAlgorithm::Sha256));
        const auto latest = QueryDigest(session, "digest_a", "Sha256");
        UNIT_ASSERT(ReadDigest(latest.GetResultSet(0)).Hash != ReadDigest(first.GetResultSet(0)).Hash);
    }

    Y_UNIT_TEST(ChecksumFeatureFlagCheckedAtExecution) {
        TKikimrRunner kikimr(TKikimrSettings().SetWithSampleTables(false));
        auto tableClient = kikimr.GetTableClient();
        auto session = tableClient.CreateSession().GetValueSync().GetSession();
        PrepareTables(session);
        auto client = kikimr.GetQueryClient();
        auto& appData = kikimr.GetTestServer().GetRuntime()->GetAppData();
        NKikimrConfig::TFeatureFlags flags = appData.FeatureFlags;

        const TString aggregate = TStringBuilder() << DigestFactorySql() << "SELECT "
            << DigestExpression("TableRow()", "CityHash64") << " FROM digest_a;";
        for (const auto& query : {ChecksumStatement("digest_a"), aggregate}) {
            const auto queryResult = client.ExecuteQuery(query, NYdb::NQuery::TTxControl::BeginTx().CommitTx()).GetValueSync();
            UNIT_ASSERT_VALUES_EQUAL_C(queryResult.GetStatus(), EStatus::PRECONDITION_FAILED, queryResult.GetIssues().ToString());
            UNIT_ASSERT_STRING_CONTAINS(queryResult.GetIssues().ToString(), "CHECKSUM TABLE is disabled");

            const auto prepare = session.PrepareDataQuery(query).GetValueSync();
            UNIT_ASSERT_C(prepare.IsSuccess(), prepare.GetIssues().ToString());
            auto prepared = prepare.GetQuery();

            flags.SetEnableChecksumTable(true);
            appData.UpdateRuntimeFlags(flags);
            const auto enabled = prepared.Execute(TTxControl::BeginTx().CommitTx()).GetValueSync();
            UNIT_ASSERT_C(enabled.IsSuccess(), enabled.GetIssues().ToString());

            auto enabledScan = tableClient.StreamExecuteScanQuery(query).GetValueSync();
            CompareYson(FormatResultSetYson(enabled.GetResultSet(0)), StreamResultToYson(enabledScan));

            flags.SetEnableChecksumTable(false);
            appData.UpdateRuntimeFlags(flags);
            const auto disabled = prepared.Execute(TTxControl::BeginTx().CommitTx()).GetValueSync();
            UNIT_ASSERT_VALUES_EQUAL_C(disabled.GetStatus(), EStatus::PRECONDITION_FAILED, disabled.GetIssues().ToString());
            UNIT_ASSERT_STRING_CONTAINS(disabled.GetIssues().ToString(), "CHECKSUM TABLE is disabled");

            auto disabledScan = tableClient.StreamExecuteScanQuery(query).GetValueSync();
            StreamResultToYson(disabledScan, false, EStatus::PRECONDITION_FAILED, "CHECKSUM TABLE is disabled");
        }

        auto scan = tableClient.StreamExecuteScanQuery("SELECT COUNT(*) FROM digest_a;").GetValueSync();
        CompareYson("[[3u]]", StreamResultToYson(scan));

        const auto scalar = session.ExecuteDataQuery("SELECT Digest::CityHash(StablePickle(TableRow())) FROM digest_a;",
            TTxControl::BeginTx().CommitTx()).GetValueSync();
        UNIT_ASSERT_C(scalar.IsSuccess(), scalar.GetIssues().ToString());
    }

    Y_UNIT_TEST(CommandAlgorithmsPartitionsAndEmptyTables) {
        TKikimrRunner kikimr(ChecksumTableSettings());
        auto session =
            kikimr.GetTableClient().CreateSession().GetValueSync().GetSession();
        PrepareTables(session);

        const auto defaultResult = QueryChecksum(session, "digest_a");
        AssertDigest(ReadChecksum(defaultResult.GetResultSet(0)),
                     ExpectedDigest(NDigest::EAlgorithm::CityHash64));
        for (auto algorithm :
             {NDigest::EAlgorithm::CityHash64, NDigest::EAlgorithm::CityHash128,
              NDigest::EAlgorithm::Sha256}) {
            const auto name = NDigest::GetAlgorithmName(algorithm);
            for (TStringBuf table : {"digest_a", "digest_b"}) {
                const auto result = QueryChecksum(session, table, name);
                AssertDigest(ReadChecksum(result.GetResultSet(0)),
                             ExpectedDigest(algorithm));
            }
            const auto empty = QueryChecksum(session, "digest_empty", name);
            AssertDigest(ReadChecksum(empty.GetResultSet(0)),
                         NDigest::TState(algorithm));
        }
    }

    Y_UNIT_TEST(CanonicalizationIsTypeDirectedInPhysicalPlan) {
        TKikimrRunner kikimr(ChecksumTableSettings());
        auto session = kikimr.GetTableClient().CreateSession().GetValueSync().GetSession();
        PrepareTables(session);
        const auto schema = session.ExecuteSchemeQuery(R"(
            CREATE TABLE digest_json_doc (
                key Uint64 NOT NULL, doc JsonDocument, PRIMARY KEY (key)
            );
        )").GetValueSync();
        UNIT_ASSERT_C(schema.IsSuccess(), schema.GetIssues().ToString());
        const auto data = session.ExecuteDataQuery(R"(
            UPSERT INTO digest_json_doc (key, doc)
            VALUES (1, JsonDocument('[1,"alpha",2,"beta"]')), (2, NULL);
        )", TTxControl::BeginTx().CommitTx()).GetValueSync();
        UNIT_ASSERT_C(data.IsSuccess(), data.GetIssues().ToString());

        for (auto algorithm : {NDigest::EAlgorithm::CityHash64, NDigest::EAlgorithm::CityHash128, NDigest::EAlgorithm::Sha256}) {
            const auto name = NDigest::GetAlgorithmName(algorithm);
            auto direct = [&](TStringBuf row, TStringBuf table) -> TString {
                return TStringBuilder() << DigestFactorySql() << "SELECT "
                                        << DigestExpression(row, name) << " FROM " << table << ";";
            };
            const TVector<std::pair<TString, bool>> cases = {
                {ChecksumStatement("digest_a", name), false},
                {direct("TableRow()", "digest_a"), false},
                {direct("AsStruct(AsList(value) AS `JsonDocument`)", "digest_a"), false},
                {ChecksumStatement("digest_json_doc", name), true},
                {direct("AsStruct(AsList(doc) AS nested)", "digest_json_doc"), true},
            };
            for (const auto& [query, needsCanonicalization] : cases) {
                const auto result = session.ExplainDataQuery(query).GetValueSync();
                UNIT_ASSERT_C(result.IsSuccess(), result.GetIssues().ToString());
                const auto& ast = result.GetAst();
                UNIT_ASSERT(!ast.empty());
                UNIT_ASSERT_STRING_CONTAINS(ast, "DigestAggregate.AggregateAddValue");
                UNIT_ASSERT_VALUES_EQUAL_C(
                    ast.find("DigestAggregate.Canonicalize") != std::string::npos,
                    needsCanonicalization, TStringBuilder() << query << "\n" << ast);
            }
        }
    }

    Y_UNIT_TEST(CommandResolvesTablePaths) {
        auto settings = ChecksumTableSettings();
        auto* alias = settings.AppConfig.MutableResourcePathPrefixMapping()->AddRules();
        alias->SetSrc("/alias");
        alias->SetDst("/Root");
        TKikimrRunner kikimr(settings);
        auto session =
            kikimr.GetTableClient().CreateSession().GetValueSync().GetSession();
        PrepareTables(session);
        const auto expected = ExpectedDigest(NDigest::EAlgorithm::CityHash64);
        for (TStringBuf table : {"`/Root/digest_a`", "`/alias/digest_a`", "db.digest_a"}) {
            const auto result = QueryChecksum(session, table);
            AssertDigest(ReadChecksum(result.GetResultSet(0)), expected);
        }
        NOperation::TOperationClient operations(kikimr.GetDriver());
        const auto list = operations.List<TChecksumOperation>().GetValueSync();
        UNIT_ASSERT_C(list.IsSuccess(), list.GetIssues().ToString());
        UNIT_ASSERT_VALUES_EQUAL(list.GetList().size(), 3);
        for (const auto& op : list.GetList()) {
            UNIT_ASSERT_VALUES_EQUAL(op.Metadata().Path, "/Root/digest_a");
        }
        const auto use = QueryChecksum(session, "digest_a", {}, "USE db;\n");
        AssertDigest(ReadChecksum(use.GetResultSet(0)), expected);
        const auto bound = QueryChecksum(session, "$table", {}, "$table = 'digest_a';\n");
        AssertDigest(ReadChecksum(bound.GetResultSet(0)), expected);

        auto directory =
            kikimr.GetSchemeClient().MakeDirectory("/Root/checksum").GetValueSync();
        UNIT_ASSERT_C(directory.IsSuccess(), directory.GetIssues().ToString());
        auto schema = session
                          .ExecuteSchemeQuery(R"(
            CREATE TABLE `/Root/checksum/select` (
                key Uint64 NOT NULL, value Utf8, PRIMARY KEY (key)
            );
        )")
                          .GetValueSync();
        UNIT_ASSERT_C(schema.IsSuccess(), schema.GetIssues().ToString());
        auto data = session
                        .ExecuteDataQuery(R"(
            UPSERT INTO `/Root/checksum/select` (key, value)
            VALUES (1, "one"u), (11, NULL), (21, "three"u);
        )", TTxControl::BeginTx().CommitTx())
                        .GetValueSync();
        UNIT_ASSERT_C(data.IsSuccess(), data.GetIssues().ToString());
        const auto prefixed =
            QueryChecksum(session, "`select`", {},
                          "PRAGMA TablePathPrefix(\"/Root/checksum\");\n");
        AssertDigest(ReadChecksum(prefixed.GetResultSet(0)), expected);
        const auto absolute =
            QueryChecksum(session, "`/Root/checksum/select`");
        AssertDigest(ReadChecksum(absolute.GetResultSet(0)), expected);

        const auto missing = session
                                 .ExecuteDataQuery("CHECKSUM TABLE missing_digest;",
                                                   TTxControl::BeginTx().CommitTx())
                                 .GetValueSync();
        UNIT_ASSERT_VALUES_EQUAL_C(missing.GetStatus(), EStatus::SCHEME_ERROR,
                                   missing.GetIssues().ToString());
        UNIT_ASSERT_STRING_CONTAINS(missing.GetIssues().ToString(),
                                    "missing_digest");
    }

    Y_UNIT_TEST(CommandValidatesAlgorithmOnEmptyInput) {
        TKikimrRunner kikimr(ChecksumTableSettings());
        auto session =
            kikimr.GetTableClient().CreateSession().GetValueSync().GetSession();
        PrepareTables(session);
        for (TStringBuf table : {"digest_a", "digest_empty"}) {
            for (TStringBuf algorithm : {"Sha512", "sha256", ""}) {
                const auto result = session.ExecuteDataQuery(
                    TStringBuilder() << "CHECKSUM TABLE " << table
                                     << " WITH (ALGORITHM = \"" << algorithm << "\");",
                    TTxControl::BeginTx().CommitTx()).GetValueSync();
                UNIT_ASSERT(!result.IsSuccess());
                UNIT_ASSERT_STRING_CONTAINS(result.GetIssues().ToString(),
                    TStringBuilder() << "Unsupported CHECKSUM TABLE algorithm: " << algorithm);
            }
        }
    }

    Y_UNIT_TEST(SessionlessChecksumOfSystemViewAtSessionLimit) {
        auto settings = ChecksumTableSettings();
        settings.FeatureFlags.SetEnableScriptExecutionOperations(false);
        settings.AppConfig.MutableTableServiceConfig()->SetSessionsLimitPerNode(1);
        TKikimrRunner kikimr(settings);
        auto scan = kikimr.GetTableClient().StreamExecuteScanQuery(
            "CHECKSUM TABLE `/Root/.sys/partition_stats`;").GetValueSync();
        UNIT_ASSERT_C(scan.IsSuccess(), scan.GetIssues().ToString());
        UNIT_ASSERT_STRING_CONTAINS(StreamResultToYson(scan), "CityHash64");
        NOperation::TOperationClient operations(kikimr.GetDriver());
        const auto list = operations.List<TChecksumOperation>().GetValueSync();
        UNIT_ASSERT_C(list.IsSuccess(), list.GetIssues().ToString());
        UNIT_ASSERT_VALUES_EQUAL(list.GetList().size(), 1);
        const auto& op = list.GetList().front();
        UNIT_ASSERT_VALUES_EQUAL(op.Metadata().Path, "/Root/.sys/partition_stats");
        UNIT_ASSERT(op.Ready() && op.Result());
    }

    Y_UNIT_TEST_TWIN(ChecksumOperationWhileScanning, AbortWaiter) {
        TKikimrRunner kikimr(ChecksumTableSettings().SetUseRealThreads(false));
        auto& runtime = *kikimr.GetTestServer().GetRuntime();
        auto session = kikimr.RunCall([&] {
            auto session = kikimr.GetTableClient().CreateSession().GetValueSync().GetSession();
            PrepareTables(session);
            return session;
        });
        NOperation::TOperationClient operations(kikimr.GetDriver());
        const auto sql = TString("PRAGMA TablePathPrefix('/Root');\n") + ChecksumStatement("digest_a", "Sha256");
        TBlockEvents<TEvKqp::TEvScriptResponse> lostAck(runtime, [&](const auto& ev) {
            return AbortWaiter && IsChecksumScriptExecutionId(ev->Get()->ExecutionId);
        });
        auto reads = BlockDigestReads(runtime);
        TExecDataQuerySettings settings;
        if (AbortWaiter) {
            settings.OperationTimeout(TDuration::Seconds(10));
        }
        auto future = session.ExecuteDataQuery(sql, TTxControl::BeginTx(TTxSettings::SnapshotRO()).CommitTx(), settings);
        runtime.WaitFor("checksum table read", [&] { return !reads.empty(); });

        const auto list = runtime.WaitFuture(operations.List<TChecksumOperation>());
        UNIT_ASSERT_C(list.IsSuccess(), list.GetIssues().ToString());
        UNIT_ASSERT_VALUES_EQUAL(list.GetList().size(), 1);
        const auto& id = list.GetList().front().Id();
        auto active = runtime.WaitFuture(operations.Get<TChecksumOperation>(id));
        UNIT_ASSERT(!active.Ready());
        UNIT_ASSERT(!active.Result());
        const auto scripts = runtime.WaitFuture(operations.List<NQuery::TScriptExecutionOperation>());
        UNIT_ASSERT_C(scripts.IsSuccess(), scripts.GetIssues().ToString());
        UNIT_ASSERT(scripts.GetList().empty());
        const auto privateId = OperationIdFromExecutionId(MakeChecksumScriptExecutionId(*id.GetValue("id").at(0)));
        UNIT_ASSERT_VALUES_EQUAL(runtime.WaitFuture(operations.Get<NQuery::TScriptExecutionOperation>(privateId)).Status().GetStatus(), EStatus::NOT_FOUND);
        UNIT_ASSERT_VALUES_EQUAL(runtime.WaitFuture(kikimr.GetQueryClient().FetchScriptResults(privateId, 0)).GetStatus(), EStatus::NOT_FOUND);
        UNIT_ASSERT_VALUES_EQUAL(runtime.WaitFuture(operations.Cancel(privateId)).GetStatus(), EStatus::NOT_FOUND);
        UNIT_ASSERT_VALUES_EQUAL(runtime.WaitFuture(operations.Forget(privateId)).GetStatus(), EStatus::NOT_FOUND);
        UNIT_ASSERT_VALUES_EQUAL(active.Metadata().Path, "/Root/digest_a");
        UNIT_ASSERT_VALUES_EQUAL(runtime.WaitFuture(operations.Forget(id)).GetStatus(), EStatus::PRECONDITION_FAILED);

        if (!AbortWaiter) {
            UNIT_ASSERT(runtime.WaitFuture(operations.Cancel(id)).IsSuccess());
        }
        const auto caller = runtime.WaitFuture(future, TDuration::Seconds(30));
        UNIT_ASSERT_VALUES_EQUAL_C(caller.GetStatus(), AbortWaiter ? EStatus::TIMEOUT : EStatus::CANCELLED,
            caller.GetIssues().ToString());
        if (AbortWaiter) {
            const auto followup = runtime.WaitFuture(session.ExecuteDataQuery("SELECT 42u;", TTxControl::BeginTx().CommitTx()));
            UNIT_ASSERT_C(followup.IsSuccess(), followup.GetIssues().ToString());
            UNIT_ASSERT(!runtime.WaitFuture(operations.Get<TChecksumOperation>(id)).Ready());
        }
        reads.Stop().Unblock();
        const auto terminal = WaitForChecksum(runtime, operations, id);
        if (AbortWaiter) {
            UNIT_ASSERT_VALUES_EQUAL(lostAck.size(), 1u);
            UNIT_ASSERT(terminal.Result());
            const auto& row = *terminal.Result();
            AssertDigest({row.Version, TString(row.Algorithm), row.Count, TString(row.Hash)},
                ExpectedDigest(NDigest::EAlgorithm::Sha256));
        } else {
            UNIT_ASSERT_VALUES_EQUAL(terminal.Status().GetStatus(), EStatus::CANCELLED);
            UNIT_ASSERT(!terminal.Result());
        }
    }

    Y_UNIT_TEST(ChecksumFinishesAfterClientDisconnectAndSchemeShardRestart) {
        TKikimrRunner kikimr(ChecksumTableSettings().SetUseRealThreads(false));
        auto& runtime = *kikimr.GetTestServer().GetRuntime();
        kikimr.RunCall([&] {
            auto session = kikimr.GetTableClient().CreateSession().GetValueSync().GetSession();
            PrepareTables(session);
            return true;
        });

        ui32 scans = 0;
        const auto observer = runtime.AddObserver<TEvKqp::TEvQueryRequest>([&](const auto& ev) {
            if (ev->Recipient == MakeKqpProxyID(runtime.GetNodeId()) &&
                ev->Get()->GetType() == NKikimrKqp::QUERY_TYPE_SQL_GENERIC_SCRIPT && ev->Get()->GetQuery().Contains("CHECKSUM TABLE")) {
                ++scans;
            }
        });
        auto reads = BlockDigestReads(runtime);
        auto stream = kikimr.GetQueryClient().StreamExecuteQuery(ChecksumStatement("digest_a"),
            NQuery::TTxControl::BeginTx().CommitTx());
        runtime.WaitFor("background checksum reading", [&] { return !reads.empty(); });
        auto iterator = runtime.WaitFuture(stream);
        UNIT_ASSERT_C(iterator.IsSuccess(), iterator.GetIssues().ToString());
        iterator.Cancel();
        UNIT_ASSERT(!runtime.WaitFuture(iterator.ReadNext()).IsSuccess());

        NOperation::TOperationClient operations(kikimr.GetDriver());
        const auto list = runtime.WaitFuture(operations.List<TChecksumOperation>());
        UNIT_ASSERT_C(list.IsSuccess(), list.GetIssues().ToString());
        UNIT_ASSERT_VALUES_EQUAL(list.GetList().size(), 1);
        const auto& op = list.GetList().front();
        UNIT_ASSERT(!op.Ready());
        // Lose the original observer as well as the registry. Only a new observer can publish the result.
        using NSchemeShard::TEvChecksum;
        TBlockEvents<TEvChecksum::TEvUpdateRequest> updates(runtime, [](const auto& ev) {
            return !ev->Get()->Record.HasRecoveryCookie();
        });
        RebootTablet(runtime, Tests::SchemeRoot, runtime.AllocateEdgeActor());
        reads.Stop().Unblock();
        runtime.SimulateSleep(TEvChecksum::WorkerLease);
        const auto completed = WaitForChecksum(runtime, operations, op.Id());
        UNIT_ASSERT_VALUES_EQUAL(scans, 1u);
        UNIT_ASSERT(completed.Metadata().BytesProcessed.value_or(0) > 0);
        const auto expected = ExpectedDigest(NDigest::EAlgorithm::CityHash64);
        AssertOperationDigest(completed, {NDigest::TState::Version, "CityHash64", expected.GetCount(), HexEncode(expected.GetHashBytes())});
    }

    Y_UNIT_TEST_TWIN(ChecksumResourcePool, PoolDeadline) {
        auto settings = ChecksumTableSettings().SetUseRealThreads(false);
        settings.FeatureFlags.SetEnableResourcePools(true);
        TKikimrRunner kikimr(settings);
        auto& runtime = *kikimr.GetTestServer().GetRuntime();
        auto session = kikimr.RunCall([&] {
            auto tables = kikimr.GetTableClient().CreateSession().GetValueSync().GetSession();
            PrepareTables(tables);
            auto client = kikimr.GetQueryClient();
            const auto create = client.ExecuteQuery(
                "CREATE RESOURCE POOL checksums WITH (concurrent_query_limit = 1, query_cancel_after_seconds = 30);",
                NQuery::TTxControl::NoTx()).GetValueSync();
            UNIT_ASSERT_C(create.IsSuccess(), create.GetIssues().ToString());
            return client.GetSession().GetValueSync().GetSession();
        });

        NOperation::TOperationClient operations(kikimr.GetDriver());
        const auto cancelWaiter = [&] {
            auto cancel = MakeHolder<TEvKqp::TEvCancelQueryRequest>();
            cancel->Record.MutableRequest()->SetSessionId(TString(session.GetId()));
            runtime.Send(new IEventHandle(MakeKqpProxyID(runtime.GetNodeId()), runtime.AllocateEdgeActor(), cancel.Release()));
        };
        if (!PoolDeadline) {
            TBlockEvents<NWorkloadManager::TEvContinueRequest> admission(runtime, [](const auto& ev) {
                return ev->Get()->PoolId == "checksums";
            });
            auto queued = session.ExecuteQuery(ChecksumStatement("digest_a"), NQuery::TTxControl::BeginTx().CommitTx(),
                NQuery::TExecuteQuerySettings().ResourcePool("checksums"));
            runtime.WaitFor("checksum waiting for admission", [&] { return !admission.empty(); });
            const auto list = runtime.WaitFuture(operations.List<TChecksumOperation>());
            UNIT_ASSERT_C(list.IsSuccess(), list.GetIssues().ToString());
            UNIT_ASSERT(list.GetList().empty());
            cancelWaiter();
            UNIT_ASSERT_VALUES_EQUAL(runtime.WaitFuture(queued).GetStatus(), EStatus::CANCELLED);
            admission.Stop().Unblock();
        }

        auto reads = BlockDigestReads(runtime);
        auto query = session.ExecuteQuery(ChecksumStatement("digest_a"), NQuery::TTxControl::BeginTx().CommitTx(),
            NQuery::TExecuteQuerySettings().ResourcePool("checksums"));
        runtime.WaitFor("pooled checksum scanning", [&] { return !reads.empty(); });
        reads.Stop();
        const auto admitted = runtime.WaitFuture(operations.List<TChecksumOperation>());
        UNIT_ASSERT_C(admitted.IsSuccess(), admitted.GetIssues().ToString());
        UNIT_ASSERT_VALUES_EQUAL(admitted.GetList().size(), 1);
        UNIT_ASSERT(!admitted.GetList().front().Ready());
        if (PoolDeadline) {
            cancelWaiter();
            UNIT_ASSERT_VALUES_EQUAL(runtime.WaitFuture(query).GetStatus(), EStatus::CANCELLED);
            const auto& id = admitted.GetList().front().Id();
            UNIT_ASSERT(!runtime.WaitFuture(operations.Get<TChecksumOperation>(id)).Ready());
            UNIT_ASSERT_VALUES_EQUAL(WaitForChecksum(runtime, operations, id).Status().GetStatus(), EStatus::CANCELLED);
            reads.Unblock();
        } else {
            reads.Unblock();
            const auto result = runtime.WaitFuture(query);
            UNIT_ASSERT_C(result.IsSuccess(), result.GetIssues().ToString());
            AssertDigest(ReadChecksum(result.GetResultSet(0)), ExpectedDigest(NDigest::EAlgorithm::CityHash64));
        }
    }

    Y_UNIT_TEST_TWIN(ChecksumOperationFirstOnlySchema, Arrow) {
        TKikimrRunner kikimr(ChecksumTableSettings());
        auto session = kikimr.GetTableClient().CreateSession().GetValueSync().GetSession();
        PrepareTables(session);
        const auto format = Arrow ? TResultSet::EFormat::Arrow : TResultSet::EFormat::Value;
        const auto result = kikimr.GetQueryClient().ExecuteQuery(ChecksumStatement("digest_a", "Sha256"),
            NQuery::TTxControl::BeginTx().CommitTx(),
            NQuery::TExecuteQuerySettings().Format(format).SchemaInclusionMode(NQuery::ESchemaInclusionMode::FirstOnly)).GetValueSync();
        UNIT_ASSERT_C(result.IsSuccess(), result.GetIssues().ToString());
        UNIT_ASSERT_VALUES_EQUAL(result.GetResultSets().size(), 1);
        const auto& rows = result.GetResultSet(0);
        UNIT_ASSERT_VALUES_EQUAL(TArrowAccessor::Format(rows), format);
        if (Arrow) {
            UNIT_ASSERT(!TArrowAccessor::GetArrowSchema(rows).empty());
            UNIT_ASSERT_VALUES_EQUAL(TArrowAccessor::GetArrowBatches(rows).size(), 1);
        } else {
            AssertDigest(ReadChecksum(rows), ExpectedDigest(NDigest::EAlgorithm::Sha256));
        }
        NOperation::TOperationClient operations(kikimr.GetDriver());
        const auto list = operations.List<TChecksumOperation>().GetValueSync();
        UNIT_ASSERT_C(list.IsSuccess(), list.GetIssues().ToString());
        UNIT_ASSERT_VALUES_EQUAL(list.GetList().size(), 1);
        const auto expected = ExpectedDigest(NDigest::EAlgorithm::Sha256);
        AssertOperationDigest(list.GetList().front(),
            {NDigest::TState::Version, "Sha256", expected.GetCount(), HexEncode(expected.GetHashBytes())});
    }

    Y_UNIT_TEST(PreparedChecksumOperationLifecycle) {
        TKikimrRunner kikimr(ChecksumTableSettings());
        auto session = kikimr.GetTableClient().CreateSession().GetValueSync().GetSession();
        PrepareTables(session);
        NOperation::TOperationClient operations(kikimr.GetDriver());

        const auto prepare = session.PrepareDataQuery(ChecksumStatement("digest_empty", "Sha256")).GetValueSync();
        UNIT_ASSERT_C(prepare.IsSuccess(), prepare.GetIssues().ToString());
        QueryDigest(session, "digest_a", "Sha256");
        const auto empty = operations.List<TChecksumOperation>().GetValueSync();
        UNIT_ASSERT_C(empty.IsSuccess(), empty.GetIssues().ToString());
        UNIT_ASSERT(empty.GetList().empty());

        auto prepared = prepare.GetQuery();
        const auto data = prepared.Execute(TTxControl::BeginTx().CommitTx()).GetValueSync();
        UNIT_ASSERT_C(data.IsSuccess(), data.GetIssues().ToString());
        const auto digest = ReadChecksum(data.GetResultSet(0));
        AssertDigest(digest, NDigest::TState(NDigest::EAlgorithm::Sha256));
        const auto second = prepared.Execute(TTxControl::BeginTx().CommitTx()).GetValueSync();
        UNIT_ASSERT_C(second.IsSuccess(), second.GetIssues().ToString());

        const auto page = operations.List<TChecksumOperation>(1).GetValueSync();
        UNIT_ASSERT_C(page.IsSuccess(), page.GetIssues().ToString());
        UNIT_ASSERT_VALUES_EQUAL(page.GetList().size(), 1);
        UNIT_ASSERT(!page.NextPageToken().empty());
        const auto next = operations.List<TChecksumOperation>(1, page.NextPageToken()).GetValueSync();
        UNIT_ASSERT_C(next.IsSuccess(), next.GetIssues().ToString());
        UNIT_ASSERT_VALUES_EQUAL(next.GetList().size(), 1);
        UNIT_ASSERT(next.NextPageToken().empty());
        UNIT_ASSERT_VALUES_UNEQUAL(page.GetList()[0].Id().ToString(), next.GetList()[0].Id().ToString());

        const auto& id = page.GetList()[0].Id();
        auto op = operations.Get<TChecksumOperation>(id).GetValueSync();
        UNIT_ASSERT_VALUES_EQUAL(op.Metadata().Path, "/Root/digest_empty");
        AssertOperationDigest(op, digest);
        UNIT_ASSERT(operations.Cancel(id).GetValueSync().IsSuccess());
        UNIT_ASSERT(operations.Forget(id).GetValueSync().IsSuccess());
        UNIT_ASSERT_VALUES_EQUAL(operations.Get<TChecksumOperation>(id).GetValueSync().Status().GetStatus(), EStatus::NOT_FOUND);
    }

    Y_UNIT_TEST(CommandQueryService) {
        TKikimrRunner kikimr(ChecksumTableSettings());
        auto session =
            kikimr.GetTableClient().CreateSession().GetValueSync().GetSession();
        PrepareTables(session);
        auto client = kikimr.GetQueryClient();
        for (auto algorithm :
             {NDigest::EAlgorithm::CityHash64, NDigest::EAlgorithm::CityHash128,
              NDigest::EAlgorithm::Sha256}) {
            const auto result =
                client
                    .ExecuteQuery(
                        ChecksumStatement("digest_a",
                                          NDigest::GetAlgorithmName(algorithm)),
                        NYdb::NQuery::TTxControl::BeginTx(
                            NYdb::NQuery::TTxSettings::SnapshotRO())
                            .CommitTx())
                    .GetValueSync();
            UNIT_ASSERT_C(result.IsSuccess(), result.GetIssues().ToString());
            UNIT_ASSERT_VALUES_EQUAL(result.GetResultSets().size(), 1);
            AssertDigest(ReadChecksum(result.GetResultSet(0)),
                         ExpectedDigest(algorithm));
        }
        const auto batch =
            client
                .ExecuteQuery(
                    "CHECKSUM TABLE digest_a; CHECKSUM TABLE digest_empty;",
                    NYdb::NQuery::TTxControl::BeginTx().CommitTx())
                .GetValueSync();
        UNIT_ASSERT_C(batch.IsSuccess(), batch.GetIssues().ToString());
        UNIT_ASSERT_VALUES_EQUAL(batch.GetResultSets().size(), 2);
        AssertDigest(ReadChecksum(batch.GetResultSet(0)),
                     ExpectedDigest(NDigest::EAlgorithm::CityHash64));
        AssertDigest(ReadChecksum(batch.GetResultSet(1)),
                     NDigest::TState(NDigest::EAlgorithm::CityHash64));
        const auto mixed = client.ExecuteQuery(
            "UPSERT INTO digest_empty (key) VALUES (42ul); CHECKSUM TABLE digest_a;",
            NYdb::NQuery::TTxControl::BeginTx().CommitTx()).GetValueSync();
        UNIT_ASSERT_C(mixed.IsSuccess(), mixed.GetIssues().ToString());
        AssertDigest(ReadChecksum(mixed.GetResultSet(0)), ExpectedDigest(NDigest::EAlgorithm::CityHash64));
        NOperation::TOperationClient operations(kikimr.GetDriver());
        const auto list = operations.List<TChecksumOperation>().GetValueSync();
        UNIT_ASSERT_C(list.IsSuccess(), list.GetIssues().ToString());
        UNIT_ASSERT_VALUES_EQUAL(list.GetList().size(), 3);
    }

    Y_UNIT_TEST(CommandResultRowsLimitDoesNotLimitInput) {
        TKikimrRunner kikimr(ChecksumTableSettings());
        auto session = kikimr.GetTableClient().CreateSession().GetValueSync().GetSession();
        PrepareTables(session);
        auto client = kikimr.GetQueryClient();
        const TStringBuf prefix = "PRAGMA ResultRowsLimit = \"1\";\n";

        for (auto algorithm : {NDigest::EAlgorithm::CityHash64, NDigest::EAlgorithm::CityHash128, NDigest::EAlgorithm::Sha256}) {
            const auto name = NDigest::GetAlgorithmName(algorithm);
            for (TStringBuf table : {"digest_a", "digest_b", "digest_empty"}) {
                const auto expected = table == "digest_empty" ? NDigest::TState(algorithm) : ExpectedDigest(algorithm);
                const auto dataResult = QueryChecksum(session, table, name, prefix);
                AssertDigest(ReadChecksum(dataResult.GetResultSet(0)), expected);

                const auto queryResult = client.ExecuteQuery(
                    TStringBuilder() << prefix << ChecksumStatement(table, name),
                    NYdb::NQuery::TTxControl::BeginTx(NYdb::NQuery::TTxSettings::SnapshotRO()).CommitTx())
                    .GetValueSync();
                UNIT_ASSERT_C(queryResult.IsSuccess(), queryResult.GetIssues().ToString());
                UNIT_ASSERT_VALUES_EQUAL(queryResult.GetResultSets().size(), 1);
                AssertDigest(ReadChecksum(queryResult.GetResultSet(0)), expected);
            }
        }
    }

    Y_UNIT_TEST(CommandIgnoresSystemColumns) {
        TKikimrRunner kikimr(ChecksumTableSettings());
        auto session =
            kikimr.GetTableClient().CreateSession().GetValueSync().GetSession();
        PrepareTables(session);
        for (TStringBuf prefix : {
                 "",
                 "PRAGMA EnableSystemColumns = \"false\";\n",
                 "PRAGMA kikimr.EnableSystemColumns = \"true\";\n"}) {
            for (auto algorithm :
                 {NDigest::EAlgorithm::CityHash64, NDigest::EAlgorithm::CityHash128,
                  NDigest::EAlgorithm::Sha256}) {
                for (TStringBuf table : {"digest_a", "digest_b"}) {
                    const auto result =
                        QueryChecksum(session, table, NDigest::GetAlgorithmName(algorithm), prefix);
                    AssertDigest(ReadChecksum(result.GetResultSet(0)),
                                 ExpectedDigest(algorithm));
                }
            }
        }
    }

    Y_UNIT_TEST(CommandIgnoresExtraSystemColumnPrefixes) {
        TKikimrRunner kikimr(ChecksumTableSettings());
        auto session = kikimr.GetTableClient().CreateSession().GetValueSync().GetSession();
        PrepareTables(session);
        const auto schema = session.ExecuteSchemeQuery(R"(
            CREATE TABLE digest_extra_system_columns (
                key Uint64 NOT NULL, value Utf8, __ydb_row_id Uint64,
                PRIMARY KEY (key)
            );
        )").GetValueSync();
        UNIT_ASSERT_C(schema.IsSuccess(), schema.GetIssues().ToString());
        const auto data = session.ExecuteDataQuery(R"(
            UPSERT INTO digest_extra_system_columns (key, value)
            SELECT key, value FROM digest_a;
        )", TTxControl::BeginTx().CommitTx()).GetValueSync();
        UNIT_ASSERT_C(data.IsSuccess(), data.GetIssues().ToString());
        // KQP configures __ydb_row_id as an extra system-column prefix.
        const auto visible = session.ExecuteDataQuery("SELECT * FROM digest_extra_system_columns;",
            TTxControl::BeginTx().CommitTx()).GetValueSync();
        UNIT_ASSERT_C(visible.IsSuccess(), visible.GetIssues().ToString());
        UNIT_ASSERT_VALUES_EQUAL(visible.GetResultSet(0).ColumnsCount(), 2);
        for (auto algorithm : {NDigest::EAlgorithm::CityHash64, NDigest::EAlgorithm::CityHash128, NDigest::EAlgorithm::Sha256}) {
            const auto result = QueryChecksum(session, "digest_extra_system_columns", NDigest::GetAlgorithmName(algorithm));
            AssertDigest(ReadChecksum(result.GetResultSet(0)), ExpectedDigest(algorithm));
        }
    }

    Y_UNIT_TEST(PublicationIsCheckedAtExecution) {
        TKikimrRunner kikimr(ChecksumTableSettings());
        auto session = kikimr.GetTableClient().CreateSession().GetValueSync().GetSession();
        PrepareTables(session);
        const TString sql = "CHECKSUM TABLE digest_a WITH (PUBLISH_TO_CHANGEFEEDS = ('feed'))";
        const auto explain = session.ExplainDataQuery(sql).GetValueSync();
        UNIT_ASSERT_C(explain.IsSuccess(), explain.GetIssues().ToString());
        UNIT_ASSERT_STRING_CONTAINS(explain.GetPlan(), "PublishChecksum");
        auto prepared = session.PrepareDataQuery(sql).GetValueSync();
        UNIT_ASSERT_C(prepared.IsSuccess(), prepared.GetIssues().ToString());
        auto result = prepared.GetQuery().Execute(TTxControl::BeginTx().CommitTx()).GetValueSync();
        UNIT_ASSERT_VALUES_EQUAL(result.GetStatus(), NYdb::EStatus::PRECONDITION_FAILED);
        UNIT_ASSERT_STRING_CONTAINS(result.GetIssues().ToString(), "CDC checksums are disabled");
        auto ordinary =
            session.ExecuteDataQuery("CHECKSUM TABLE digest_a WITH (ALGORITHM = 'Sha256')", TTxControl::BeginTx().CommitTx()).GetValueSync();
        UNIT_ASSERT_C(ordinary.IsSuccess(), ordinary.GetIssues().ToString());
        AssertDigest(ReadChecksum(ordinary.GetResultSet(0)), ExpectedDigest(NDigest::EAlgorithm::Sha256));

        auto& appData = kikimr.GetTestServer().GetRuntime()->GetAppData();
        NKikimrConfig::TFeatureFlags flags = appData.FeatureFlags;
        flags.SetEnableAsyncReplicationChecksumCheck(true);
        flags.SetEnableChecksumTable(false);
        appData.UpdateRuntimeFlags(flags);
        auto disabled = prepared.GetQuery().Execute(TTxControl::BeginTx().CommitTx()).GetValueSync();
        UNIT_ASSERT_VALUES_EQUAL(disabled.GetStatus(), NYdb::EStatus::PRECONDITION_FAILED);
        UNIT_ASSERT_STRING_CONTAINS(disabled.GetIssues().ToString(), "CHECKSUM TABLE is disabled");
    }

    Y_UNIT_TEST(PublicationRejectsReadOnlyTransactions) {
        auto settings = ChecksumTableSettings();
        settings.FeatureFlags.SetEnableAsyncReplicationChecksumCheck(true);
        TKikimrRunner kikimr(settings);
        auto session = kikimr.GetTableClient().CreateSession().GetValueSync().GetSession();
        const auto schema = session
                                .ExecuteSchemeQuery(R"(
            CREATE TABLE digest_a (key Uint64 NOT NULL, PRIMARY KEY (key));
            ALTER TABLE digest_a ADD CHANGEFEED feed WITH (FORMAT = 'JSON', MODE = 'UPDATES');
        )")
                                .GetValueSync();
        UNIT_ASSERT_C(schema.IsSuccess(), schema.GetIssues().ToString());

        const TString sql = "CHECKSUM TABLE digest_a WITH (PUBLISH_TO_CHANGEFEEDS = ('feed'))";
        auto prepared = session.PrepareDataQuery(sql).GetValueSync();
        UNIT_ASSERT_C(prepared.IsSuccess(), prepared.GetIssues().ToString());
        for (const auto& mode : { TTxSettings::SnapshotRO(), TTxSettings::StaleRO(), TTxSettings::OnlineRO(),
                 TTxSettings::OnlineRO(TTxOnlineSettings().AllowInconsistentReads(true)) }) {
            const auto result = prepared.GetQuery().Execute(TTxControl::BeginTx(mode).CommitTx()).GetValueSync();
            UNIT_ASSERT_VALUES_EQUAL_C(result.GetStatus(), EStatus::PRECONDITION_FAILED, result.GetIssues().ToString());
            UNIT_ASSERT_STRING_CONTAINS(result.GetIssues().ToString(), "read-only transaction");
        }

        NTopic::TTopicClient topics(kikimr.GetDriver());
        const auto feed = topics.DescribeTopic("/Root/digest_a/feed", NTopic::TDescribeTopicSettings().IncludeStats(true)).GetValueSync();
        UNIT_ASSERT_C(feed.IsSuccess(), feed.GetIssues().ToString());
        const auto& partitions = feed.GetTopicDescription().GetPartitions();
        UNIT_ASSERT_VALUES_EQUAL(partitions.size(), 1);
        const auto& stats = partitions.front().GetPartitionStats();
        UNIT_ASSERT(stats);
        UNIT_ASSERT_VALUES_EQUAL(stats->GetEndOffset(), 0);
    }

    Y_UNIT_TEST(PublicationScanInheritsAdmittedPool) {
        auto settings = ChecksumTableSettings();
        settings.SetUseRealThreads(false).SetNodeCount(2);
        settings.FeatureFlags.SetEnableResourcePools(true);
        settings.FeatureFlags.SetEnableAsyncReplicationChecksumCheck(true);
        TKikimrRunner kikimr(settings);
        auto client = kikimr.RunCall([&] {
            return kikimr.GetQueryClient();
        });
        const auto setup = kikimr.RunCall([&] {
            return client
                .ExecuteQuery(R"(
                CREATE TABLE digest_a (key Uint64 NOT NULL, PRIMARY KEY (key)) WITH (PARTITION_AT_KEYS = (10, 20));
                ALTER TABLE digest_a ADD CHANGEFEED feed WITH (FORMAT = 'JSON', MODE = 'UPDATES');
                CREATE RESOURCE POOL checksum_pool WITH (CONCURRENT_QUERY_LIMIT = 1, TOTAL_CPU_LIMIT_PERCENT_PER_NODE = 25);
            )", NQuery::TTxControl::NoTx())
                .GetValueSync();
        });
        UNIT_ASSERT_C(setup.IsSuccess(), setup.GetIssues().ToString());

        auto& runtime = *kikimr.GetTestServer().GetRuntime();
        ui32 admissions = 0;
        auto admissionObserver = runtime.AddObserver<NWorkloadManager::TEvContinueRequest>([&](auto& ev) {
            if (ev->Get()->PoolId == "checksum_pool") {
                ++admissions;
            }
        });
        ui32 scanTasks = 0;
        auto taskObserver = runtime.AddObserver<TEvKqpNode::TEvStartKqpTasksRequest>([&](auto& ev) {
            const auto& tasks = ev->Get()->Record;
            if (tasks.GetUseBatchPool()) {
                ++scanTasks;
                UNIT_ASSERT_VALUES_EQUAL(tasks.GetPoolId(), "checksum_pool");
                UNIT_ASSERT_VALUES_EQUAL(tasks.GetPoolMaxCpuShare(), 0.25);
            }
        });

        const auto result = kikimr.RunCall([&] {
            return client
                .ExecuteQuery("CHECKSUM TABLE digest_a WITH (PUBLISH_TO_CHANGEFEEDS = ('feed'))", NQuery::TTxControl::BeginTx().CommitTx(),
                    NQuery::TExecuteQuerySettings().ResourcePool("checksum_pool").ClientTimeout(TDuration::Seconds(30)))
                .GetValueSync();
        });
        UNIT_ASSERT_C(result.IsSuccess(), result.GetIssues().ToString());
        UNIT_ASSERT_VALUES_EQUAL(admissions, 1);
        UNIT_ASSERT_GT(scanTasks, 0);
    }

    Y_UNIT_TEST_TWIN(PublicationCancellationAbortsRunningScan, CancelAfter) {
        auto settings = ChecksumTableSettings();
        settings.SetUseRealThreads(false).SetNodeCount(2);
        settings.FeatureFlags.SetEnableAsyncReplicationChecksumCheck(true);
        TKikimrRunner kikimr(settings);
        auto session = kikimr.RunCall([&] {
            return kikimr.GetTableClient().CreateSession().GetValueSync().GetSession();
        });
        auto& runtime = *kikimr.GetTestServer().GetRuntime();
        auto setup = runtime.WaitFuture(session.ExecuteSchemeQuery(R"(
            CREATE TABLE digest_a (key Uint64 NOT NULL, PRIMARY KEY (key)) WITH (PARTITION_AT_KEYS = (10, 20));
            ALTER TABLE digest_a ADD CHANGEFEED feed WITH (FORMAT = 'JSON', MODE = 'UPDATES');
        )"));
        UNIT_ASSERT_C(setup.IsSuccess(), setup.GetIssues().ToString());

        const auto cancelAfter = TDuration::Seconds(10);
        TActorId scanSession;
        auto scan = runtime.AddObserver<TEvKqp::TEvQueryRequest>([&](auto& ev) {
            if (ev->Get()->IsInternalCall() && ev->Get()->GetRequestType() == NRequestTypes::ChecksumTable && ev->Get()->GetSessionId()) {
                scanSession = ev->GetRecipientRewrite();
                if (CancelAfter) {
                    UNIT_ASSERT(ev->Get()->GetOperationTimeout() > cancelAfter);
                }
            }
        });
        TBlockEvents<TEvKqpNode::TEvStartKqpTasksRequest> tasks(runtime, [](const auto& ev) {
            return ev->Get()->Record.GetUseBatchPool();
        });
        TExecDataQuerySettings querySettings;
        if (CancelAfter) {
            querySettings.CancelAfter(cancelAfter).OperationTimeout(TDuration::Minutes(1));
        }
        auto query = session.ExecuteDataQuery("CHECKSUM TABLE digest_a WITH (PUBLISH_TO_CHANGEFEEDS = ('feed'))",
            TTxControl::BeginTx().CommitTx(), querySettings);
        runtime.WaitFor("checksum scan tasks", [&] {
            return scanSession && !tasks.empty();
        }, TDuration::Seconds(10));

        bool aborted = false;
        auto abort = runtime.AddObserver<TEvKqp::TEvAbortExecution>([&](auto& ev) {
            aborted |= ev->Sender == scanSession;
        });
        TAsyncStatus close;
        if (CancelAfter) {
            runtime.SimulateSleep(cancelAfter);
        } else {
            close = session.Close();
        }
        runtime.WaitFor("inner session aborting its scan", [&] {
            return aborted;
        }, TDuration::Seconds(10));
        tasks.Stop().Unblock();
        UNIT_ASSERT_VALUES_EQUAL(runtime.WaitFuture(query).GetStatus(), EStatus::CANCELLED);
        if (!CancelAfter) {
            const auto closed = runtime.WaitFuture(close);
            UNIT_ASSERT_C(closed.IsSuccess(), closed.GetIssues().ToString());
        }
    }

    Y_UNIT_TEST(PublicationReportsSourceScanStatsAndRu) {
        auto settings = ChecksumTableSettings();
        settings.FeatureFlags.SetEnableAsyncReplicationChecksumCheck(true);
        TKikimrRunner kikimr(settings);
        auto session = kikimr.GetTableClient().CreateSession().GetValueSync().GetSession();
        PrepareTables(session);
        const auto populate = session
                                  .ExecuteDataQuery(R"(
            UPSERT INTO digest_a SELECT key FROM AS_TABLE(ListMap(ListFromRange(0ul, 512ul), ($k) -> (AsStruct($k AS key))));
        )", TTxControl::BeginTx().CommitTx())
                                  .GetValueSync();
        UNIT_ASSERT_C(populate.IsSuccess(), populate.GetIssues().ToString());
        const auto feed =
            session.ExecuteSchemeQuery("ALTER TABLE digest_a ADD CHANGEFEED feed WITH (FORMAT = 'JSON', MODE = 'UPDATES')").GetValueSync();
        UNIT_ASSERT_C(feed.IsSuccess(), feed.GetIssues().ToString());

        const TString local = "CHECKSUM TABLE digest_a";
        const TString publish = local + " WITH (PUBLISH_TO_CHANGEFEEDS = ('feed'))";
        const auto execute = [&](const TString& sql, ECollectQueryStatsMode mode) {
            auto result = session
                              .ExecuteDataQuery(
                                  sql, TTxControl::BeginTx().CommitTx(), TExecDataQuerySettings().CollectQueryStats(mode).ReportCostInfo(true))
                              .GetValueSync();
            UNIT_ASSERT_C(result.IsSuccess(), result.GetIssues().ToString());
            UNIT_ASSERT_GE(result.GetConsumedRu(), 512);
            return result;
        };
        const auto reads = [](const TDataQueryResult& result) {
            UNIT_ASSERT(result.GetStats());
            const auto& stats = TProtoAccessor::GetProto(*result.GetStats());
            ui64 rows = 0;
            ui64 bytes = 0;
            for (const auto& phase : stats.query_phases()) {
                for (const auto& table : phase.table_access()) {
                    if (table.name() == "/Root/digest_a") {
                        rows += table.reads().rows();
                        bytes += table.reads().bytes();
                    }
                }
            }
            return std::pair(rows, bytes);
        };
        const auto expected = reads(execute(local, ECollectQueryStatsMode::Basic));
        UNIT_ASSERT_VALUES_EQUAL(expected.first, 512);
        UNIT_ASSERT_GT(expected.second, 0);
        const auto basic = execute(publish, ECollectQueryStatsMode::Basic);
        UNIT_ASSERT_VALUES_EQUAL(reads(basic), expected);
        UNIT_ASSERT(TProtoAccessor::GetProto(*basic.GetStats()).query_plan().empty());
        for (auto mode : { ECollectQueryStatsMode::Full, ECollectQueryStatsMode::Profile }) {
            const auto result = execute(publish, mode);
            UNIT_ASSERT_VALUES_EQUAL(reads(result), expected);
            const auto& text = TProtoAccessor::GetProto(*result.GetStats()).query_plan();
            NJson::TJsonValue plan;
            UNIT_ASSERT_C(NJson::ReadJsonTree(text, &plan), text);
            UNIT_ASSERT_STRING_CONTAINS(text, "digest_a");
            UNIT_ASSERT_C(!FindPlanNodes(plan, "Stats.Tasks").empty(), text);
            if (mode == ECollectQueryStatsMode::Profile) {
                UNIT_ASSERT_C(!FindPlanNodes(plan, "Nodes.[0].FinishedTasks").empty(), text);
            }
        }
        UNIT_ASSERT(!execute(publish, ECollectQueryStatsMode::None).GetStats());
    }

    Y_UNIT_TEST(PublicationReportsSourceScanOnceToSysView) {
        auto settings = ChecksumTableSettings();
        settings.SetUseRealThreads(false);
        settings.FeatureFlags.SetEnableAsyncReplicationChecksumCheck(true);
        TKikimrRunner kikimr(settings);
        auto session = kikimr.RunCall([&] {
            auto session = kikimr.GetTableClient().CreateSession().GetValueSync().GetSession();
            PrepareTables(session);
            return session;
        });
        auto& runtime = *kikimr.GetTestServer().GetRuntime();
        const auto feed = runtime.WaitFuture(session.ExecuteSchemeQuery(
            "ALTER TABLE digest_a ADD CHANGEFEED feed WITH (FORMAT = 'JSON', MODE = 'UPDATES')"));
        UNIT_ASSERT_C(feed.IsSuccess(), feed.GetIssues().ToString());

        TVector<TString> reportedQueries;
        auto observer = runtime.AddObserver<NSysView::TEvSysView::TEvCollectQueryStats>([&](auto& ev) {
            const auto& stats = ev->Get()->QueryStats;
            if (TStringBuf(stats.GetQueryText()).StartsWith("CHECKSUM TABLE")) {
                UNIT_ASSERT_VALUES_EQUAL(stats.GetStats().GetReadRows(), 3);
                UNIT_ASSERT_GT(stats.GetRequestUnits(), 0);
                reportedQueries.emplace_back(stats.GetQueryText());
            }
        });
        const TVector<TString> queries = {
            "CHECKSUM TABLE digest_a",
            "CHECKSUM TABLE digest_a WITH (PUBLISH_TO_CHANGEFEEDS = ('feed'))",
        };
        for (const auto& sql : queries) {
            const auto result = runtime.WaitFuture(session.ExecuteDataQuery(sql, TTxControl::BeginTx().CommitTx()));
            UNIT_ASSERT_C(result.IsSuccess(), result.GetIssues().ToString());
        }
        runtime.WaitFor("published checksum query stats", [&] {
            return IsIn(reportedQueries, queries.back());
        }, TDuration::Seconds(10));
        UNIT_ASSERT_VALUES_EQUAL(reportedQueries, queries);
    }

    Y_UNIT_TEST(PublicationReturnsPreparedAndStreamedResults) {
        auto settings = ChecksumTableSettings();
        settings.FeatureFlags.SetEnableAsyncReplicationChecksumCheck(true);
        TKikimrRunner kikimr(settings);
        auto client = kikimr.GetTableClient();
        auto session = client.CreateSession().GetValueSync().GetSession();
        PrepareTables(session);
        const auto feed =
            session.ExecuteSchemeQuery("ALTER TABLE digest_a ADD CHANGEFEED feed WITH (FORMAT = 'JSON', MODE = 'UPDATES')").GetValueSync();
        UNIT_ASSERT_C(feed.IsSuccess(), feed.GetIssues().ToString());

        const TString sql = "CHECKSUM TABLE digest_a WITH (ALGORITHM = 'Sha256', PUBLISH_TO_CHANGEFEEDS = ('feed'))";
        auto prepared = session.PrepareDataQuery(sql).GetValueSync();
        UNIT_ASSERT_C(prepared.IsSuccess(), prepared.GetIssues().ToString());
        auto result = prepared.GetQuery().Execute(TTxControl::BeginTx().CommitTx()).GetValueSync();
        UNIT_ASSERT_C(result.IsSuccess(), result.GetIssues().ToString());
        UNIT_ASSERT_VALUES_EQUAL(result.GetResultSets().size(), 1);
        AssertDigest(ReadChecksum(result.GetResultSet(0)), ExpectedDigest(NDigest::EAlgorithm::Sha256));
        auto scan = client.StreamExecuteScanQuery(sql).GetValueSync();
        CompareYson(FormatResultSetYson(result.GetResultSet(0)), StreamResultToYson(scan));
    }

    Y_UNIT_TEST(CommandIncludesTransactionLocalWrites) {
        TKikimrRunner kikimr(ChecksumTableSettings());
        auto session = kikimr.GetTableClient().CreateSession().GetValueSync().GetSession();
        PrepareTables(session);
        auto write = session.ExecuteDataQuery("UPSERT INTO digest_a (key, value) VALUES (5, 'local'u)", TTxControl::BeginTx()).GetValueSync();
        UNIT_ASSERT_C(write.IsSuccess(), write.GetIssues().ToString());
        auto read = session.ExecuteDataQuery("CHECKSUM TABLE digest_a", TTxControl::Tx(*write.GetTransaction()).CommitTx()).GetValueSync();
        UNIT_ASSERT_C(read.IsSuccess(), read.GetIssues().ToString());
        UNIT_ASSERT_VALUES_EQUAL(ReadChecksum(read.GetResultSet(0)).Count, 4);
    }

    Y_UNIT_TEST(CommandSnapshotRemainsStableAcrossWrites) {
        TKikimrRunner kikimr(ChecksumTableSettings());
        auto session =
            kikimr.GetTableClient().CreateSession().GetValueSync().GetSession();
        PrepareTables(session);
        const auto query = ChecksumStatement("digest_a", "Sha256");
        const auto first =
            session
                .ExecuteDataQuery(query,
                                  TTxControl::BeginTx(TTxSettings::SnapshotRO()))
                .GetValueSync();
        UNIT_ASSERT_C(first.IsSuccess(), first.GetIssues().ToString());
        const auto transaction = first.GetTransaction();
        UNIT_ASSERT(transaction);
        const auto write =
            session
                .ExecuteDataQuery(
                    "UPSERT INTO digest_a (key, value) VALUES (1, \"changed\"u);",
                    TTxControl::BeginTx().CommitTx())
                .GetValueSync();
        UNIT_ASSERT_C(write.IsSuccess(), write.GetIssues().ToString());
        const auto second =
            session.ExecuteDataQuery(query, TTxControl::Tx(*transaction).CommitTx())
                .GetValueSync();
        UNIT_ASSERT_C(second.IsSuccess(), second.GetIssues().ToString());
        AssertDigest(ReadChecksum(first.GetResultSet(0)),
                     ExpectedDigest(NDigest::EAlgorithm::Sha256));
        AssertDigest(ReadChecksum(second.GetResultSet(0)),
                     ExpectedDigest(NDigest::EAlgorithm::Sha256));
        const auto latest = QueryChecksum(session, "digest_a", "Sha256");
        UNIT_ASSERT(ReadChecksum(latest.GetResultSet(0)).Hash !=
                    ReadChecksum(first.GetResultSet(0)).Hash);
        NOperation::TOperationClient operations(kikimr.GetDriver());
        const auto list = operations.List<TChecksumOperation>().GetValueSync();
        UNIT_ASSERT_C(list.IsSuccess(), list.GetIssues().ToString());
        UNIT_ASSERT_VALUES_EQUAL(list.GetList().size(), 1);
        AssertOperationDigest(list.GetList().front(), ReadChecksum(latest.GetResultSet(0)));
    }

    Y_UNIT_TEST(CommandRequiresTableReadPermission) {
        auto settings = ChecksumTableSettings().SetAuthToken("root@builtin");
        settings.FeatureFlags.SetEnableAsyncReplicationChecksumCheck(true);
        TKikimrRunner kikimr(settings);
        auto session =
            kikimr.GetTableClient().CreateSession().GetValueSync().GetSession();
        PrepareTables(session);
        auto feed =
            session.ExecuteSchemeQuery("ALTER TABLE digest_a ADD CHANGEFEED feed WITH (FORMAT = 'JSON', MODE = 'UPDATES')").GetValueSync();
        UNIT_ASSERT_C(feed.IsSuccess(), feed.GetIssues().ToString());
        const TString subject = "checksum_reader@builtin";
        const TString anotherReader = "checksum_other_reader@builtin";
        const auto connect =
            kikimr.GetSchemeClient()
                .ModifyPermissions(
                    "/Root",
                    NYdb::NScheme::TModifyPermissionsSettings()
                        .AddGrantPermissions(NYdb::NScheme::TPermissions(subject, {"ydb.database.connect"}))
                        .AddGrantPermissions(NYdb::NScheme::TPermissions(anotherReader, {"ydb.database.connect"})))
                .GetValueSync();
        UNIT_ASSERT_C(connect.IsSuccess(), connect.GetIssues().ToString());
        WaitForProxy(kikimr, subject);
        auto client = kikimr.GetTableClient(
            NYdb::NTable::TClientSettings().AuthToken(subject));
        const auto created = client.CreateSession().GetValueSync();
        UNIT_ASSERT_C(created.IsSuccess(), created.GetIssues().ToString());
        auto reader = created.GetSession();

        for (const TString& query :
             {"SELECT * FROM digest_a;", "CHECKSUM TABLE digest_a;"}) {
            const auto denied =
                reader.ExecuteDataQuery(query, TTxControl::BeginTx().CommitTx())
                    .GetValueSync();
            UNIT_ASSERT_VALUES_EQUAL_C(denied.GetStatus(), EStatus::SCHEME_ERROR,
                                       denied.GetIssues().ToString());
            UNIT_ASSERT_STRING_CONTAINS(denied.GetIssues().ToString(),
                                        "access permissions");
        }

        const auto granted =
            kikimr.GetSchemeClient()
                .ModifyPermissions(
                    "/Root/digest_a",
                    NYdb::NScheme::TModifyPermissionsSettings().AddGrantPermissions(
                        NYdb::NScheme::TPermissions(subject, {"ydb.generic.read"})))
                .GetValueSync();
        UNIT_ASSERT_C(granted.IsSuccess(), granted.GetIssues().ToString());
        Tests::TClient::RefreshPathCache(kikimr.GetTestServer().GetRuntime(),
                                         "/Root/digest_a");
        const auto allowed = QueryChecksum(reader, "digest_a");
        AssertDigest(ReadChecksum(allowed.GetResultSet(0)), ExpectedDigest(NDigest::EAlgorithm::CityHash64));
        NOperation::TOperationClient owned(kikimr.GetDriver(), TCommonClientSettings().AuthToken(subject));
        const auto list = owned.List<TChecksumOperation>().GetValueSync();
        UNIT_ASSERT_C(list.IsSuccess(), list.GetIssues().ToString());
        UNIT_ASSERT_VALUES_EQUAL(list.GetList().size(), 1);
        const auto& id = list.GetList().front().Id();
        AssertOperationDigest(owned.Get<TChecksumOperation>(id).GetValueSync(), ReadChecksum(allowed.GetResultSet(0)));

        WaitForProxy(kikimr, anotherReader);
        NOperation::TOperationClient other(kikimr.GetDriver(), TCommonClientSettings().AuthToken(anotherReader));
        const auto hidden = other.List<TChecksumOperation>().GetValueSync();
        UNIT_ASSERT_C(hidden.IsSuccess(), hidden.GetIssues().ToString());
        UNIT_ASSERT(hidden.GetList().empty());
        UNIT_ASSERT_VALUES_EQUAL(other.Get<TChecksumOperation>(id).GetValueSync().Status().GetStatus(), EStatus::NOT_FOUND);
        UNIT_ASSERT_VALUES_EQUAL(other.Cancel(id).GetValueSync().GetStatus(), EStatus::NOT_FOUND);
        UNIT_ASSERT_VALUES_EQUAL(other.Forget(id).GetValueSync().GetStatus(), EStatus::NOT_FOUND);

        NOperation::TOperationClient admin(kikimr.GetDriver());
        const auto all = admin.List<TChecksumOperation>().GetValueSync();
        UNIT_ASSERT_C(all.IsSuccess(), all.GetIssues().ToString());
        UNIT_ASSERT_VALUES_EQUAL(all.GetList().size(), 1);
        AssertOperationDigest(admin.Get<TChecksumOperation>(id).GetValueSync(), ReadChecksum(allowed.GetResultSet(0)));
        UNIT_ASSERT(admin.Cancel(id).GetValueSync().IsSuccess());
        UNIT_ASSERT(admin.Forget(id).GetValueSync().IsSuccess());
        UNIT_ASSERT_VALUES_EQUAL(owned.Get<TChecksumOperation>(id).GetValueSync().Status().GetStatus(), EStatus::NOT_FOUND);

        const TString publish = "CHECKSUM TABLE digest_a WITH (PUBLISH_TO_CHANGEFEEDS = ('feed'))";
        const auto denied = reader.ExecuteDataQuery(publish, TTxControl::BeginTx().CommitTx()).GetValueSync();
        UNIT_ASSERT_C(denied.GetStatus() == EStatus::UNAUTHORIZED || denied.GetStatus() == EStatus::SCHEME_ERROR, denied.GetIssues().ToString());
        const auto published = kikimr.GetQueryClient().ExecuteQuery(publish, NYdb::NQuery::TTxControl::BeginTx().CommitTx()).GetValueSync();
        UNIT_ASSERT_C(published.IsSuccess(), published.GetIssues().ToString());
        AssertDigest(ReadChecksum(published.GetResultSet(0)), ExpectedDigest(NDigest::EAlgorithm::CityHash64));
    }
} // Y_UNIT_TEST_SUITE(Digest)

} // namespace NKikimr::NKqp
