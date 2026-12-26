// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// One connection: which requests it sends, and how to read an answer.
#include <curl/curl.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <ctime>
#include <string>

#include "answer.h"
#include "listing.h"
#include "multipart.h"
#include "s3_config.h"
#include "s3_connection.h"
#include "s3_message.h"
#include "s3_operations.h"
#include "support/fake_store.h"
#include "support/testing.h"
#include "xml.h"

namespace verbs3 {
namespace {

// Returns a request for the only object of these tests.
S3Request MakeRequest(const std::string& method, const Payload& payload) {
  S3Request request;
  request.method = method;
  request.bucket = "bucket";
  request.key = "object";
  request.payload = payload;
  return request;
}

// libcurl would leave such a body out, or put the answer where nobody looks for
// it. So these requests must not get as far as the server.
TEST(RequestsCarryOnlyWhatTheirMethodCan) {
  const FakeStore store;
  const S3Config config = store.Config();
  S3Connection connection(&config, 0);
  std::string data = "data";
  const HttpUpload upload{data.data(), data.size()};
  const HttpDownload download{data.data(), data.size()};
  const RdmaTransfer rdma{"token", data.size()};

  for (const char* method : {"GET", "HEAD", "DELETE"}) {
    EXPECT_ERROR(connection.Run(MakeRequest(method, upload)), "can't carry");
  }
  for (const char* method : {"PUT", "POST", "HEAD", "DELETE"}) {
    EXPECT_ERROR(connection.Run(MakeRequest(method, download)), "can't carry");
  }
  for (const char* method : {"POST", "HEAD", "DELETE"}) {
    EXPECT_ERROR(connection.Run(MakeRequest(method, rdma)), "can't carry");
  }
  // There is nothing to move, or no way to do it.
  for (const char* method : {"GET", "PUT"}) {
    EXPECT_ERROR(connection.Run(MakeRequest(method, RdmaTransfer{"token", 0})),
                 "can't carry");
    EXPECT_ERROR(connection.Run(MakeRequest(method, RdmaTransfer{"", 4})),
                 "can't carry");
  }
  EXPECT_ERROR(connection.Run(MakeRequest("PUT", HttpUpload{nullptr, 4})),
               "can't carry");
  EXPECT_ERROR(connection.Run(MakeRequest("GET", HttpDownload{nullptr, 4})),
               "can't carry");
  EXPECT(store.log().empty());
}

TEST(OneConnectionCarriesAllKindsOfRequests) {
  const FakeStore store;
  const S3Config config = store.Config();
  S3Connection connection(&config, 0);
  std::string data = "data";
  const HttpUpload upload{data.data(), data.size()};
  const HttpDownload download{data.data(), data.size()};
  // One that is refused does no harm to those after it.
  EXPECT_ERROR(connection.Run(MakeRequest("GET", upload)), "can't carry");
  EXPECT(connection.Run(MakeRequest("PUT", upload)).HasSuccessStatus());
  EXPECT(store.objects().at("object") == "data");
  data[0] = 'x';
  EXPECT_EQ(connection.Run(MakeRequest("GET", download)).downloaded, 4U);
  EXPECT_EQ(data, "data");
  EXPECT(connection.Run(MakeRequest("PUT", HttpUpload{nullptr, 0}))
             .HasSuccessStatus());
  EXPECT(store.objects().at("object").empty());
  EXPECT_EQ(connection.Run(MakeRequest("GET", HttpDownload{nullptr, 0})).status,
            200);
  for (const char* method : {"HEAD", "GET", "DELETE"}) {
    EXPECT(connection.Run(MakeRequest(method, NoPayload{})).HasSuccessStatus());
  }
}

// libcurl would send a request again by itself, over a new connection. The
// server can have done the work of the first one already, or still be at it, so
// only the caller can decide what happens next. Old versions of libcurl can't
// be stopped. Then the second answer must not count.
TEST(LostRequestIsNotRepeatedInSecret) {
  // libcurl 7.80.0 can be stopped, see S3Connection.
  constexpr size_t kSent = LIBCURL_VERSION_NUM >= 0x075000 ? 1 : 2;
  for (const char* method : {"GET", "HEAD", "PUT", "POST", "DELETE"}) {
    std::atomic<bool> has_closed = false;
    FakeStore store;
    const S3Config config = store.Config();
    S3Connection connection(&config, 0);
    // libcurl does it only on a connection that has worked before.
    EXPECT_EQ(connection.Run(MakeRequest("GET", NoPayload{})).status, 404);

    store.set_faults([&](const StoreRequest& /*request*/) {
      Fault fault;
      fault.answer = has_closed.exchange(true);
      return fault;
    });
    const S3Response lost = connection.Run(MakeRequest(method, NoPayload{}));
    EXPECT_EQ(store.log().size(), 1 + kSent);
    EXPECT_EQ(lost.status, 0);
    EXPECT(!lost.HasSuccessStatus());
    EXPECT(Classify(lost) == Answer::kUnclear);
    EXPECT_CONTAINS(lost.ErrorText(), "closed");

    // The next request is not affected.
    store.set_faults(nullptr);
    EXPECT(
        connection.Run(MakeRequest("DELETE", NoPayload{})).HasSuccessStatus());
  }
}

TEST(CompletionWithoutAnAnswerIsUnknown) {
  std::atomic<bool> has_closed = false;
  FakeStore store;
  const S3Config config = store.Config();
  S3Connection connection(&config, 0);
  const std::string id = CreateUpload(connection, "bucket", "object");
  S3Request part = MakeRequest("PUT", HttpUpload{"data", 4});
  part.query = {{"partNumber", "1"}, {"uploadId", id}};
  const std::string etag = connection.Run(part).Header("etag");

  store.set_faults([&](const StoreRequest& /*request*/) {
    Fault fault;
    fault.answer = has_closed.exchange(true);
    return fault;
  });
  EXPECT_ERROR(CompleteUpload(connection, "bucket", "object", id, {etag}),
               "it is unknown whether");
  EXPECT(store.objects().at("object") == "data");  // It was completed.
}

// The connection can break after the request was sent, and then the address of
// the NIC can be gone.
TEST(SentRequestIsUnclearAlsoIfItsAddressIsGone) {
  S3Response response;
  response.curl = CURLE_INTERFACE_FAILED;
  response.sent = false;
  EXPECT(Classify(response) == Answer::kPermanentError);
  response.sent = true;
  EXPECT(Classify(response) == Answer::kUnclear);
  EXPECT(!IsRetryable(MakeRequest("PUT", RdmaTransfer{"token", 1}), response));
}

// What never left can't have had an effect.
TEST(RequestWithoutAConnectionIsNotUnclear) {
  const ClosedPort nobody;
  const S3Config config = nobody.Config();
  S3Connection connection(&config, 0);
  const S3Response response = connection.Run(MakeRequest("PUT", NoPayload{}));
  EXPECT_EQ(response.status, 0);
  EXPECT(Classify(response) == Answer::kTransientError);
}

TEST(HeaderNamesHaveNoCase) {
  FakeStore store;
  store.set_faults([](const StoreRequest& /*request*/) {
    Fault fault;
    fault.reply = EmptyReply(200);
    fault.reply->headers["X-Amz-Mixed-CASE"] = "Value";
    return fault;
  });
  const S3Config config = store.Config();
  S3Connection connection(&config, 0);
  const S3Response response = connection.Run(MakeRequest("GET", NoPayload{}));
  for (const char* name :
       {"x-amz-mixed-case", "X-AMZ-MIXED-CASE", "X-Amz-Mixed-CASE"}) {
    EXPECT_EQ(response.Header(name), "Value");
  }
  EXPECT_EQ(response.Header("x-amz-mixed"), "");
}

// A response to a request for 4096 bytes by RDMA.
struct ReplyCase {
  const char* description;
  Direction direction;
  int status;
  // Of the headers for RDMA. Empty if there is no such header.
  const char* reply;
  const char* bytes;
  bool is_accepted;
  CURLcode curl = CURLE_OK;
};

constexpr Direction kUpload = Direction::kUpload;
constexpr Direction kDownload = Direction::kDownload;
constexpr ReplyCase kReplyCases[] = {
    {"GET confirmed", kDownload, 200, "200", "4096", true},
    {"GET without a byte count", kDownload, 200, "200", "", false},
    {"GET with too few bytes", kDownload, 200, "200", "4095", false},
    {"PUT without a byte count", kUpload, 200, "200", "", true},
    {"PUT with too few bytes", kUpload, 200, "200", "0", false},
    {"token ignored", kUpload, 200, "", "", false},
    {"declined behind HTTP 200", kUpload, 200, "501", "", false},
    {"HTTP error", kDownload, 500, "200", "4096", false},
    {"GET with a byte count that is no number", kDownload, 200, "200",
     "4096 bytes", false},
    {"PUT with a byte count that is no number", kUpload, 200, "200", "all",
     false},
    {"connection broken after the headers", kDownload, 200, "200", "4096",
     false, CURLE_RECV_ERROR},
};

TEST(RdmaNeedsAConfirmation) {
  for (const ReplyCase& test_case : kReplyCases) {
    S3Response response;
    response.status = test_case.status;
    response.curl = test_case.curl;
    if (*test_case.reply != '\0') {
      response.headers["x-amz-rdma-reply"] = test_case.reply;
    }
    if (*test_case.bytes != '\0') {
      response.headers["x-amz-rdma-bytes-transferred"] = test_case.bytes;
    }
    const bool is_accepted =
        RdmaProblem(response, test_case.direction, 4096).empty();
    const std::string description = test_case.description;
    EXPECT_EQ(description + (is_accepted ? ": yes" : ": no"),
              description + (test_case.is_accepted ? ": yes" : ": no"));
  }
}

// Returns a response with this status and, unless it is empty, this header.
S3Response ResponseWith(int status, const std::string& header = "",
                        const std::string& value = "") {
  S3Response response;
  response.status = status;
  if (!header.empty()) {
    response.headers[header] = value;
  }
  return response;
}

// Every success of HTTP that a server could send, and what it proves.
TEST(EveryOperationHasItsOwnProof) {
  const struct {
    int status;
    bool is_stored;
    bool is_whole;
    bool is_deleted;
  } cases[] = {{200, true, true, true},    {201, true, false, false},
               {202, false, false, false}, {203, false, false, false},
               {204, true, false, true},   {205, false, false, false},
               {206, false, false, false}, {404, false, false, true},
               {500, false, false, false}, {0, false, false, false}};
  const S3Request deletion = MakeRequest("DELETE", NoPayload{});
  for (const auto& test_case : cases) {
    const S3Response response = ResponseWith(test_case.status);
    EXPECT_EQ(StoreProblem(response).empty(), test_case.is_stored);
    EXPECT_EQ(WholeObjectProblem(response).empty(), test_case.is_whole);
    EXPECT_EQ(DeletionProblem(deletion, response).empty(),
              test_case.is_deleted);
  }
}

TEST(HeadersCanRefuteAStatus) {
  EXPECT_CONTAINS(
      WholeObjectProblem(ResponseWith(200, "content-range", "bytes 0-3/8")),
      "'bytes 0-3/8'");
  S3Request deletion = MakeRequest("DELETE", NoPayload{});
  const S3Response marker = ResponseWith(204, "x-amz-delete-marker", "true");
  const S3Response version = ResponseWith(204, "x-amz-version-id", "v1");
  EXPECT_CONTAINS(DeletionProblem(deletion, marker), "keeps old versions");
  EXPECT_CONTAINS(DeletionProblem(deletion, version), "keeps old versions");
  // This is the version that had to go.
  deletion.query = {{"versionId", "v1"}};
  EXPECT_EQ(DeletionProblem(deletion, version), "");
}

// The server may still be at work on the first attempt.
TEST(PromisesAreNeitherSuccessesNorRepeated) {
  const S3Request requests[] = {
      MakeRequest("PUT", HttpUpload{"data", 4}),
      MakeRequest("PUT", RdmaTransfer{"token", 4}),
  };
  for (const S3Request& request : requests) {
    const S3Response promise = ResponseWith(202, "x-amz-rdma-reply", "200");
    EXPECT(Classify(promise) == Answer::kUnclear);
    EXPECT_CONTAINS(PayloadProblem(request, promise), "only accepted");
    EXPECT(!IsRetryable(request, promise));
  }
  // This one isn't even a promise, but the server has all of the data.
  EXPECT_EQ(PayloadProblem(requests[0], ResponseWith(206)),
            "HTTP 206 instead of 200");
  EXPECT(!IsRetryable(requests[0], ResponseWith(206)));
  // With RDMA, the server says itself that the data didn't move.
  EXPECT(
      IsRetryable(requests[1], ResponseWith(200, "x-amz-rdma-reply", "500")));
}

TEST(VersioningHasFourStates) {
  const struct {
    const char* answer;
    Versioning versioning;
    const char* problem;
  } cases[] = {
      {"", Versioning::kNeverEnabled, ""},
      {"<Status>Enabled</Status>", Versioning::kEnabled, ""},
      {"<Status>Suspended</Status>", Versioning::kSuspended, ""},
      {"<Status>Perhaps</Status>", Versioning::kUnknown, "'Perhaps'"},
      {"<Status/><Status>Enabled</Status>", Versioning::kUnknown,
       "more than one <Status>"},
  };
  for (const auto& test_case : cases) {
    FakeStore store;
    store.set_faults([&](const StoreRequest& /*request*/) {
      Fault fault;
      fault.reply = EmptyReply(200);
      fault.reply->body = std::string("<VersioningConfiguration>") +
                          test_case.answer + "</VersioningConfiguration>";
      return fault;
    });
    const S3Config config = store.Config();
    S3Connection connection(&config, 0);
    const VersioningStatus status = GetVersioningStatus(connection, "bucket");
    EXPECT(status.versioning == test_case.versioning);
    EXPECT_CONTAINS(status.problem, test_case.problem);
  }
}

TEST(EveryFailureHasOneReadableLine) {
  constexpr char kDenied[] =
      "<Error><Code>AccessDenied</Code><Message>No.</Message></Error>";
  const struct {
    int status;
    CURLcode curl;
    const char* curl_error;
    const char* body;
    std::string text;
  } cases[] = {
      {204, CURLE_OK, "", "", ""},
      // The answer to a HEAD never has a body.
      {403, CURLE_OK, "", "", "HTTP 403: wrong credentials or no permission"},
      {403, CURLE_OK, "", kDenied, "HTTP 403, AccessDenied: No."},
      {404, CURLE_OK, "", "", "HTTP 404: not found"},
      {412, CURLE_OK, "", "",
       "HTTP 412 (the object changed while it was being downloaded)"},
      {500, CURLE_OK, "", "no XML", "HTTP 500"},
      {0, CURLE_OK, "", "", "server 10.0.0.1: no response"},
      {0, CURLE_COULDNT_CONNECT, "", "",
       std::string("server 10.0.0.1: ") +
           curl_easy_strerror(CURLE_COULDNT_CONNECT)},
      {200, CURLE_PARTIAL_FILE, "the end is missing", "",
       "server 10.0.0.1: the end is missing"},
      // A server must not be able to control the terminal, or to add lines.
      {200, CURLE_RECV_ERROR, "a\x1b[2Jb\r\nc\x7f", "",
       "server 10.0.0.1: a [2Jb  c "},
      {500, CURLE_OK, "",
       "<Error><Code>Bad</Code><Message>one\ntwo</Message></Error>",
       "HTTP 500, Bad: one two"},
  };
  for (const auto& test_case : cases) {
    S3Response response;
    response.status = test_case.status;
    response.curl = test_case.curl;
    response.curl_error = test_case.curl_error;
    response.body = test_case.body;
    response.server_ip = "10.0.0.1";
    EXPECT_EQ(response.ErrorText(), test_case.text);
  }
}

// However long a transfer takes, it is fine as long as data moves.
TEST(OnlySilenceEndsATransfer) {
  FakeStore store;
  store.Put("object", std::string(100'000, 'x'));
  const S3Config config = store.Config();
  S3Connection connection(&config, 0);
  std::string buffer(100'000, '\0');
  S3Request request =
      MakeRequest("GET", HttpDownload{buffer.data(), buffer.size()});
  request.patience_seconds = 1;

  Fault slow;
  slow.pause_between_pieces = std::chrono::milliseconds(300);
  store.set_faults([slow](const StoreRequest& /*request*/) { return slow; });
  const S3Response response = connection.Run(request);
  EXPECT_EQ(response.ErrorText(), "");
  EXPECT(response.seconds > 2);
  EXPECT_EQ(buffer, std::string(100'000, 'x'));

  Fault silent;
  silent.delay = std::chrono::seconds(4);
  store.set_faults(
      [silent](const StoreRequest& /*request*/) { return silent; });
  EXPECT_EQ(connection.Run(request).curl, CURLE_OPERATION_TIMEDOUT);
  request.payload = NoPayload{};
  EXPECT_EQ(connection.Run(request).curl, CURLE_OPERATION_TIMEDOUT);
}

// Windows starts to count in 1601, which nanoseconds in 64 bits can't express.
TEST(DatesOfEveryCenturyAreRead) {
  const struct {
    const char* date;
    time_t seconds;
  } cases[] = {{"0001-01-01T00:00:00Z", -62'135'596'800},
               {"1601-01-01T00:00:00Z", -11'644'473'600},
               {"1970-01-01T00:00:00Z", 0},
               {"9999-12-31T23:59:59Z", 253'402'300'799}};
  for (const auto& test_case : cases) {
    const std::string page =
        std::string(
            "<ListBucketResult><IsTruncated>false</IsTruncated>"
            "<Contents><Key>a</Key><Size>1</Size><LastModified>") +
        test_case.date + "</LastModified></Contents></ListBucketResult>";
    EXPECT_EQ(ParseListingPage(ParseXml(page).value()).objects.at(0).modified,
              test_case.seconds);
  }
}

}  // namespace
}  // namespace verbs3
