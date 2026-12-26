// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What the answer to a request means: whether it proves that the server did
// what it was asked for, and whether to ask again.
//
// A complete answer with a 2xx is not enough. Over plain HTTP it takes this:
//
//   PUT            status 200, 201 or 204
//   GET            status 200 for the whole object, 206 for a range, and the
//                  headers have to name the right one, see range.h
//   HEAD           status 200, and no word of a range
//   DELETE         status 200 or 204, or 404, and no old version is kept
//   POST, listing  status 200 with the right document, see control_request.h
//
// With RDMA, the status describes the empty body of the HTTP request. So there,
// any 2xx but 202 will do, but the server also has to confirm the transfer in
// headers of its own, see RdmaProblem().
//
// Status 202 never proves anything. The server only accepted the request: it
// may still be at work, or fail later without telling anybody.
#ifndef VERBS3_ANSWER_H_
#define VERBS3_ANSWER_H_

#include <cstdint>
#include <string>

#include "s3_message.h"

namespace verbs3 {

// ---- For every request ------------------------------------------------------

// What an answer says about its request.
enum class Answer {
  // No error. Whether that is enough depends on the request, see below.
  kSuccess,
  // The server did nothing, but may do it if asked again: it refused for now,
  // or there was no connection to it.
  kTransientError,
  // The server refused.
  kPermanentError,
  // The server may have the request, but there was no answer, none that makes
  // sense, or only a promise. So it may or may not have acted, or still do so.
  kUnclear,
};

// Returns what the status and the error code of the response say. S3 can report
// an error in the body of a success, and this doesn't look for one there.
Answer Classify(const S3Response& response);

// Returns an empty string for Answer::kSuccess, otherwise the reason, for the
// user.
std::string AnswerProblem(const S3Response& response);

// Returns true if a server that answers with this error code may accept the
// same request later.
bool IsTransient(const std::string& error_code);

// ---- Is it done? ------------------------------------------------------------
//
// Each of these looks for one proof. They return an empty string if the
// response has it, otherwise the reason, for the user.

// That the server stored the body of a PUT.
std::string StoreProblem(const S3Response& response);

// That the response to a HEAD, or to a GET without a range, is about the whole
// object. Not for RDMA: WholeDownloadProblem() of range.h is for both.
std::string WholeObjectProblem(const S3Response& response);

// That nothing is left of what a DELETE names. This is an object or, if the
// query says so, one version of it. An object isn't gone if the server keeps
// its data as an old version.
std::string DeletionProblem(const S3Request& request,
                            const S3Response& response);

// That a payload of `size` bytes moved by RDMA. Of a download, only its buffer
// can prove that, so this isn't enough there.
std::string RdmaProblem(const S3Response& response, Direction direction,
                        uint64_t size);

// That all of the payload of a request moved, with whatever transport. This is
// the part that all requests of the engine have in common. The source has to
// check the rest: which bytes a download brought, see range.h, and for a
// request without a payload, everything but the 2xx.
std::string PayloadProblem(const S3Request& request,
                           const S3Response& response);

// ---- What else it says ------------------------------------------------------

// Returns the ID of the version that an upload created, also if the rest of the
// answer got lost. That is an empty string in a bucket without versioning.
std::string CreatedVersion(const S3Response& response);

// ---- Another attempt? -------------------------------------------------------

// Returns true if a data request that failed is worth another attempt. It isn't
// if the server declines RDMA, or if it may still store what it already has.
bool IsRetryable(const S3Request& request, const S3Response& response);

// Returns true if asking again can lead to a better answer than this one. Only
// for requests that move no data, and of which a second one does no harm.
// `answer` is what the response means. The caller may know more about that than
// Classify().
bool CanAskAgain(Answer answer, const S3Response& response);

}  // namespace verbs3

#endif  // VERBS3_ANSWER_H_
