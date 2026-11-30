// Copyright 2026 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "google/cloud/bigquery_unified/internal/arrow_reader.h"
#include "google/cloud/bigquery_unified/mocks/mock_stream_range.h"
#include "google/cloud/bigquery_unified/testing_util/status_matchers.h"
#include "google/cloud/options.h"
#include <arrow/api.h>
#include <arrow/ipc/api.h>
#include <gmock/gmock.h>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace google::cloud::bigquery_unified_internal {
GOOGLE_CLOUD_CPP_BIGQUERY_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::bigquery_unified::testing_util::StatusIs;
using ::testing::Eq;

std::shared_ptr<arrow::Schema> MakeTestSchema() {
  return arrow::schema({
      arrow::field("id", arrow::int64()),
      arrow::field("name", arrow::utf8()),
  });
}

std::string SerializeTestSchema(arrow::Schema const& schema) {
  auto result = arrow::ipc::SerializeSchema(schema);
  EXPECT_TRUE(result.ok()) << result.status().ToString();
  return result.ok() ? (*result)->ToString() : std::string{};
}

std::string SerializeTestBatch(std::shared_ptr<arrow::Schema> const& schema,
                               std::int64_t start_value,
                               std::int64_t num_rows) {
  arrow::Int64Builder id_builder;
  arrow::StringBuilder name_builder;
  for (std::int64_t i = 0; i < num_rows; ++i) {
    auto const val = start_value + i;
    EXPECT_TRUE(id_builder.Append(val).ok());
    EXPECT_TRUE(name_builder.Append("row_" + std::to_string(val)).ok());
  }

  std::shared_ptr<arrow::Array> id_array;
  std::shared_ptr<arrow::Array> name_array;
  EXPECT_TRUE(id_builder.Finish(&id_array).ok());
  EXPECT_TRUE(name_builder.Finish(&name_array).ok());

  auto batch = arrow::RecordBatch::Make(
      schema, num_rows, {std::move(id_array), std::move(name_array)});
  auto serialized = arrow::ipc::SerializeRecordBatch(
      *batch, arrow::ipc::IpcWriteOptions::Defaults());
  EXPECT_TRUE(serialized.ok()) << serialized.status().ToString();
  return serialized.ok() ? (*serialized)->ToString() : std::string{};
}

void VerifyBatchValues(arrow::RecordBatch const& batch,
                       std::int64_t start_value, std::int64_t num_rows) {
  auto validate_status = batch.ValidateFull();
  ASSERT_TRUE(validate_status.ok()) << validate_status.ToString();
  ASSERT_THAT(batch.num_rows(), Eq(num_rows));
  ASSERT_THAT(batch.num_columns(), Eq(2));

  auto ids = std::static_pointer_cast<arrow::Int64Array>(batch.column(0));
  auto names = std::static_pointer_cast<arrow::StringArray>(batch.column(1));
  for (std::int64_t i = 0; i < num_rows; ++i) {
    auto const expected = start_value + i;
    EXPECT_THAT(ids->Value(i), Eq(expected));
    EXPECT_THAT(names->GetString(i), Eq("row_" + std::to_string(expected)));
  }
}

TEST(ArrowReaderTest, GetArrowSchemaValid) {
  auto expected_schema = MakeTestSchema();
  StatusOr<std::pair<std::shared_ptr<arrow::Schema>,
                     std::shared_ptr<arrow::ipc::DictionaryMemo>>>
      parsed;
  {
    google::cloud::bigquery::storage::v1::ArrowSchema proto_schema;
    proto_schema.set_serialized_schema(SerializeTestSchema(*expected_schema));
    parsed = GetArrowSchema(proto_schema);
  }

  ASSERT_STATUS_OK(parsed);
  ASSERT_NE(parsed->first, nullptr);
  ASSERT_NE(parsed->second, nullptr);
  EXPECT_TRUE(parsed->first->Equals(*expected_schema));
}

TEST(ArrowReaderTest, GetArrowSchemaInvalid) {
  google::cloud::bigquery::storage::v1::ArrowSchema proto_schema;
  proto_schema.set_serialized_schema("not a valid arrow schema");

  auto parsed = GetArrowSchema(proto_schema);
  EXPECT_THAT(parsed, StatusIs(StatusCode::kInternal));
}

TEST(ArrowReaderTest, GetArrowRecordBatchOutlivesSourceProto) {
  constexpr std::int64_t kNumRows = 64;
  auto schema = MakeTestSchema();
  auto dictionary = std::make_shared<arrow::ipc::DictionaryMemo>();

  std::shared_ptr<arrow::RecordBatch> batch;
  {
    google::cloud::bigquery::storage::v1::ArrowRecordBatch proto_batch;
    proto_batch.set_serialized_record_batch(
        SerializeTestBatch(schema, 100, kNumRows));
    auto parsed =
        GetArrowRecordBatch(std::move(proto_batch), schema, dictionary);
    ASSERT_STATUS_OK(parsed);
    batch = *std::move(parsed);
  }

  // Overwrite freed heap memory to catch any non-owning buffer references.
  std::vector<std::string> heap_churn(64, std::string(1024, 'X'));
  EXPECT_FALSE(heap_churn.empty());

  VerifyBatchValues(*batch, 100, kNumRows);
}

TEST(ArrowReaderTest, GetArrowRecordBatchFromConstLvalueOutlivesSourceProto) {
  constexpr std::int64_t kNumRows = 64;
  auto schema = MakeTestSchema();
  auto dictionary = std::make_shared<arrow::ipc::DictionaryMemo>();

  std::shared_ptr<arrow::RecordBatch> batch;
  {
    google::cloud::bigquery::storage::v1::ArrowRecordBatch proto_batch;
    proto_batch.set_serialized_record_batch(
        SerializeTestBatch(schema, 200, kNumRows));
    auto const& const_ref = proto_batch;
    auto parsed = GetArrowRecordBatch(const_ref, schema, dictionary);
    ASSERT_STATUS_OK(parsed);
    batch = *std::move(parsed);
  }

  VerifyBatchValues(*batch, 200, kNumRows);
}

TEST(ArrowReaderTest, GetArrowRecordBatchInvalid) {
  auto schema = MakeTestSchema();
  auto dictionary = std::make_shared<arrow::ipc::DictionaryMemo>();
  google::cloud::bigquery::storage::v1::ArrowRecordBatch proto_batch;
  proto_batch.set_serialized_record_batch("not a valid arrow record batch");

  auto parsed = GetArrowRecordBatch(std::move(proto_batch), schema, dictionary);
  EXPECT_THAT(parsed, StatusIs(StatusCode::kInternal));
}

TEST(ArrowReaderTest, RetainedBatchesOutliveReaderAndStream) {
  constexpr std::int64_t kNumRows = 64;
  constexpr std::int64_t kNumBatches = 3;
  auto schema = MakeTestSchema();
  auto dictionary = std::make_shared<arrow::ipc::DictionaryMemo>();

  std::vector<std::shared_ptr<arrow::RecordBatch>> retained_batches;
  {
    std::vector<google::cloud::bigquery::storage::v1::ReadRowsResponse>
        responses;
    responses.reserve(kNumBatches);
    for (std::int64_t b = 0; b < kNumBatches; ++b) {
      google::cloud::bigquery::storage::v1::ReadRowsResponse resp;
      resp.mutable_arrow_record_batch()->set_serialized_record_batch(
          SerializeTestBatch(schema, b * 1000, kNumRows));
      resp.set_row_count(kNumRows);
      responses.push_back(std::move(resp));
    }

    auto factory = [responses = std::move(responses)](
                       google::cloud::bigquery::storage::v1::
                           ReadRowsRequest const& request) mutable {
      EXPECT_THAT(request.read_stream(), Eq("projects/p/streams/s"));
      return std::make_shared<
          StreamRange<google::cloud::bigquery::storage::v1::ReadRowsResponse>>(
          bigquery_unified_mocks::MakeStreamRange<
              google::cloud::bigquery::storage::v1::ReadRowsResponse>(
              std::move(responses)));
    };

    auto range = google::cloud::internal::MakeStreamRange<
        std::shared_ptr<arrow::RecordBatch>>(
        google::cloud::internal::MakeImmutableOptions(Options{}),
        ArrowRecordBatchReader("projects/p/streams/s", schema, dictionary,
                               std::move(factory)));

    for (auto& batch : range) {
      ASSERT_STATUS_OK(batch);
      retained_batches.push_back(*std::move(batch));
    }
  }

  ASSERT_THAT(retained_batches.size(), Eq(kNumBatches));
  for (std::int64_t b = 0; b < kNumBatches; ++b) {
    VerifyBatchValues(*retained_batches[b], b * 1000, kNumRows);
  }

  auto table = arrow::Table::FromRecordBatches(retained_batches);
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  EXPECT_TRUE((*table)->ValidateFull().ok());
  EXPECT_THAT((*table)->num_rows(), Eq(kNumBatches * kNumRows));
}

TEST(ArrowReaderTest, PropagatesStreamErrorAfterValidBatch) {
  constexpr std::int64_t kNumRows = 64;
  auto schema = MakeTestSchema();
  auto dictionary = std::make_shared<arrow::ipc::DictionaryMemo>();

  google::cloud::bigquery::storage::v1::ReadRowsResponse resp;
  resp.mutable_arrow_record_batch()->set_serialized_record_batch(
      SerializeTestBatch(schema, 500, kNumRows));
  resp.set_row_count(kNumRows);

  std::vector<google::cloud::bigquery::storage::v1::ReadRowsResponse> responses;
  responses.push_back(std::move(resp));

  auto factory = [responses = std::move(responses)](
                     google::cloud::bigquery::storage::v1::
                         ReadRowsRequest const&) mutable {
    return std::make_shared<
        StreamRange<google::cloud::bigquery::storage::v1::ReadRowsResponse>>(
        bigquery_unified_mocks::MakeStreamRange<
            google::cloud::bigquery::storage::v1::ReadRowsResponse>(
            std::move(responses),
            Status(StatusCode::kUnavailable, "stream broken")));
  };

  auto range = google::cloud::internal::MakeStreamRange<
      std::shared_ptr<arrow::RecordBatch>>(
      google::cloud::internal::MakeImmutableOptions(Options{}),
      ArrowRecordBatchReader("projects/p/streams/s", schema, dictionary,
                             std::move(factory)));

  std::vector<std::shared_ptr<arrow::RecordBatch>> retained_batches;
  Status final_status;
  for (auto& batch : range) {
    if (!batch) {
      final_status = std::move(batch).status();
      break;
    }
    retained_batches.push_back(*std::move(batch));
  }

  EXPECT_THAT(final_status, StatusIs(StatusCode::kUnavailable));
  ASSERT_THAT(retained_batches.size(), Eq(1));
  VerifyBatchValues(*retained_batches[0], 500, kNumRows);
}

TEST(ArrowReaderTest, PropagatesRecordBatchParseError) {
  auto schema = MakeTestSchema();
  auto dictionary = std::make_shared<arrow::ipc::DictionaryMemo>();

  google::cloud::bigquery::storage::v1::ReadRowsResponse resp;
  resp.mutable_arrow_record_batch()->set_serialized_record_batch("corrupt");

  std::vector<google::cloud::bigquery::storage::v1::ReadRowsResponse> responses;
  responses.push_back(std::move(resp));

  auto factory = [responses = std::move(responses)](
                     google::cloud::bigquery::storage::v1::
                         ReadRowsRequest const&) mutable {
    return std::make_shared<
        StreamRange<google::cloud::bigquery::storage::v1::ReadRowsResponse>>(
        bigquery_unified_mocks::MakeStreamRange<
            google::cloud::bigquery::storage::v1::ReadRowsResponse>(
            std::move(responses)));
  };

  auto range = google::cloud::internal::MakeStreamRange<
      std::shared_ptr<arrow::RecordBatch>>(
      google::cloud::internal::MakeImmutableOptions(Options{}),
      ArrowRecordBatchReader("projects/p/streams/s", schema, dictionary,
                             std::move(factory)));

  auto it = range.begin();
  ASSERT_NE(it, range.end());
  EXPECT_THAT(*it, StatusIs(StatusCode::kInternal));
}

TEST(ArrowReaderTest, EmptyStreamYieldsNoBatches) {
  auto schema = MakeTestSchema();
  auto dictionary = std::make_shared<arrow::ipc::DictionaryMemo>();

  auto factory = [](google::cloud::bigquery::storage::v1::ReadRowsRequest const&
                        request) {
    EXPECT_THAT(request.read_stream(), Eq("projects/p/streams/s"));
    return std::make_shared<
        StreamRange<google::cloud::bigquery::storage::v1::ReadRowsResponse>>(
        bigquery_unified_mocks::MakeStreamRange<
            google::cloud::bigquery::storage::v1::ReadRowsResponse>({}));
  };

  auto range = google::cloud::internal::MakeStreamRange<
      std::shared_ptr<arrow::RecordBatch>>(
      google::cloud::internal::MakeImmutableOptions(Options{}),
      ArrowRecordBatchReader("projects/p/streams/s", schema, dictionary,
                             std::move(factory)));

  EXPECT_EQ(range.begin(), range.end());
}

TEST(ArrowReaderTest, PropagatesImmediateStreamError) {
  auto schema = MakeTestSchema();
  auto dictionary = std::make_shared<arrow::ipc::DictionaryMemo>();

  auto factory = [](google::cloud::bigquery::storage::v1::ReadRowsRequest const&
                        request) {
    EXPECT_THAT(request.read_stream(), Eq("projects/p/streams/s"));
    return std::make_shared<
        StreamRange<google::cloud::bigquery::storage::v1::ReadRowsResponse>>(
        bigquery_unified_mocks::MakeStreamRange<
            google::cloud::bigquery::storage::v1::ReadRowsResponse>(
            {}, Status(StatusCode::kPermissionDenied, "denied")));
  };

  auto range = google::cloud::internal::MakeStreamRange<
      std::shared_ptr<arrow::RecordBatch>>(
      google::cloud::internal::MakeImmutableOptions(Options{}),
      ArrowRecordBatchReader("projects/p/streams/s", schema, dictionary,
                             std::move(factory)));

  auto it = range.begin();
  ASSERT_NE(it, range.end());
  EXPECT_THAT(*it, StatusIs(StatusCode::kPermissionDenied));
  ++it;
  EXPECT_EQ(it, range.end());
}

}  // namespace
GOOGLE_CLOUD_CPP_BIGQUERY_INLINE_NAMESPACE_END
}  // namespace google::cloud::bigquery_unified_internal
