// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The object that the test of a path uploads, and what is known about it.
#ifndef VERBS3_CHECK_OBJECT_H_
#define VERBS3_CHECK_OBJECT_H_

#include <string>

#include "s3_config.h"
#include "s3_message.h"
#include "s3_url.h"

namespace verbs3 {

// The names of all test objects start with this, below what the user named.
inline constexpr char kCheckKeyStart[] = "verbs3-check-";

// Has a random name. Whoever uploads it says so before and after, because only
// then does Delete() know what can be there.
class CheckObject {
 public:
  // `s3` must outlive this.
  CheckObject(const S3Config* s3, const S3Url& parent);
  CheckObject(const CheckObject&) = delete;
  CheckObject& operator=(const CheckObject&) = delete;

  // Returns a request for this object.
  S3Request RequestFor(const std::string& method, const Payload& payload) const;

  // Notes that an upload begins. Without the other call, nobody knows how it
  // ended.
  void UploadStarted();
  // Notes what the answer to the upload says.
  void UploadEnded(const S3Response& response);
  // Returns true if the server says that it has the object. How large that is
  // is another question.
  bool is_stored() const { return state_ == State::kStored; }

  // Deletes the object if it can exist, also after Ctrl-C. Prints a note if
  // something can be left. Returns false if the object can still be there.
  bool Delete() const noexcept;

 private:
  // What came of the last upload.
  enum class State {
    // There was none.
    kNeverSent,
    // The server refused it. Delete() asks it to delete the object anyway.
    kRefused,
    // The server may still store it.
    kUnclear,
    kStored,
  };

  // Does what Delete() does, but throws Error if the object can still be there.
  void DeleteOrThrow() const;

  const S3Config* const s3_;
  const std::string bucket_;
  const std::string key_;
  State state_ = State::kNeverSent;
  // The version that the upload created, or empty if the server named none.
  std::string version_;
};

}  // namespace verbs3

#endif  // VERBS3_CHECK_OBJECT_H_
