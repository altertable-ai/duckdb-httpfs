#include "catch.hpp"

#include "s3/mock_s3_server.hpp"
#include "s3/s3_test_helper.hpp"

#include "duckdb.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"

namespace duckdb {

namespace {

struct S3ReadOnlySecretTest {
public:
	template <class CALLBACK>
	static string RequireError(CALLBACK callback) {
		try {
			callback();
		} catch (std::exception &ex) {
			return ex.what();
		}
		FAIL("Expected operation to throw");
		return string();
	}

	static MockS3ServerConfig ServerConfig(const string &key) {
		MockS3ServerConfig config;
		config.object.key = key;
		return config;
	}

	static void Configure(Connection &con) {
		S3TestHelper::RequireQueryOk(con, "SET httpfs_client_implementation='httplib'");
		S3TestHelper::RequireQueryOk(con, "SET httpfs_connection_caching=false");
		S3TestHelper::RequireQueryOk(con, "SET enable_global_s3_configuration=false");
	}

	static void CreateSecret(Connection &con, const string &name, const string &scope, const MockS3Server &server,
	                         bool read_only) {
		S3TestHelper::RequireQueryOk(con, StringUtil::Format(R"(
CREATE OR REPLACE SECRET %s (
	TYPE S3,
	SCOPE '%s',
	KEY_ID '%s',
	SECRET 'READ_ONLY_TEST_SECRET',
	REGION 'us-east-1',
	ENDPOINT '%s',
	USE_SSL false,
	URL_STYLE 'path',
	READ_ONLY %s
))",
		                                                     name, scope, name, server.Endpoint(),
		                                                     read_only ? "true" : "false"));
	}

	static string ReadAll(Connection &con, const string &path) {
		auto &fs = FileSystem::GetFileSystem(*con.context);
		auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ);
		string result(NumericCast<idx_t>(handle->GetFileSize()), '\0');
		handle->Read(QueryContext(*con.context), &result[0], result.size(), 0);
		return result;
	}

	static void Write(Connection &con, const string &path) {
		auto &fs = FileSystem::GetFileSystem(*con.context);
		auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		string payload = "written";
		handle->Write(QueryContext(*con.context), &payload[0], payload.size());
		handle->Close();
	}

	static bool SentAnyWrite(const vector<MockS3RequestObservation> &observations) {
		for (auto &observation : observations) {
			if (observation.method != "GET" && observation.method != "HEAD") {
				return true;
			}
		}
		return false;
	}
};

} // namespace

TEST_CASE("S3 READ_ONLY secrets read but refuse writes and removals", "[httpfs][s3][secret][read-only]") {
	MockS3Server server(S3ReadOnlySecretTest::ServerConfig("catalog/object.bin"));
	DuckDB db(nullptr);
	Connection con(db);
	S3TestHelper::LoadExtension(db);
	S3ReadOnlySecretTest::Configure(con);
	S3ReadOnlySecretTest::CreateSecret(con, "catalog_secret", "s3://refresh-bucket/catalog/", server, true);

	const string path = "s3://refresh-bucket/catalog/object.bin";
	auto copy_result = con.Query(StringUtil::Format("COPY (SELECT 42 AS i) TO '%s' (FORMAT csv)", path));
	REQUIRE(copy_result->HasError());
	REQUIRE(StringUtil::Contains(copy_result->GetError(), "its secret is READ_ONLY"));

	// the file system looks secrets up in the connection's transaction
	S3TestHelper::RequireQueryOk(con, "BEGIN TRANSACTION");
	REQUIRE(S3ReadOnlySecretTest::ReadAll(con, path) == server.ObjectData());
	auto &fs = FileSystem::GetFileSystem(*con.context);
	REQUIRE(StringUtil::Contains(S3ReadOnlySecretTest::RequireError([&]() { S3ReadOnlySecretTest::Write(con, path); }),
	                             "its secret is READ_ONLY"));
	REQUIRE(StringUtil::Contains(S3ReadOnlySecretTest::RequireError([&]() { fs.RemoveFile(path); }),
	                             "its secret is READ_ONLY"));
	REQUIRE(StringUtil::Contains(S3ReadOnlySecretTest::RequireError([&]() { fs.RemoveFiles({path}); }),
	                             "its secret is READ_ONLY"));

	auto observations = server.Observations();
	INFO(MockS3DescribeObservations(observations));
	REQUIRE_FALSE(S3ReadOnlySecretTest::SentAnyWrite(observations));
}

TEST_CASE("S3 READ_ONLY secrets leave paths of other secrets writable", "[httpfs][s3][secret][read-only]") {
	MockS3Server server(S3ReadOnlySecretTest::ServerConfig("writable/object.bin"));
	DuckDB db(nullptr);
	Connection con(db);
	S3TestHelper::LoadExtension(db);
	S3ReadOnlySecretTest::Configure(con);
	S3ReadOnlySecretTest::CreateSecret(con, "bucket_secret", "s3://refresh-bucket/", server, false);
	S3ReadOnlySecretTest::CreateSecret(con, "catalog_secret", "s3://refresh-bucket/catalog/", server, true);

	S3TestHelper::RequireQueryOk(con, "BEGIN TRANSACTION");
	S3ReadOnlySecretTest::Write(con, "s3://refresh-bucket/writable/object.bin");
	REQUIRE(server.UploadedObject() == "written");
	REQUIRE(StringUtil::Contains(S3ReadOnlySecretTest::RequireError([&]() {
		                             S3ReadOnlySecretTest::Write(con, "s3://refresh-bucket/catalog/object.bin");
	                             }),
	                             "its secret is READ_ONLY"));
}

TEST_CASE("READ_ONLY is accepted by every S3-compatible secret type", "[httpfs][s3][secret][read-only]") {
	DuckDB db(nullptr);
	Connection con(db);
	S3TestHelper::LoadExtension(db);
	S3TestHelper::RequireQueryOk(con, "CREATE SECRET s3_secret (TYPE S3, READ_ONLY true)");
	S3TestHelper::RequireQueryOk(con, "CREATE SECRET r2_secret (TYPE R2, ACCOUNT_ID 'account', READ_ONLY true)");
	S3TestHelper::RequireQueryOk(con, "CREATE SECRET gcs_secret (TYPE GCS, READ_ONLY true)");
}

} // namespace duckdb
