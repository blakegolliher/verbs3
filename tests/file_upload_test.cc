// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The upload of one file, step by step.
#include "file_upload.h"

#include <string>

#include "local_files.h"
#include "s3_config.h"
#include "s3_connection.h"
#include "s3_url.h"
#include "support/fake_store.h"
#include "support/temporary_directory.h"
#include "support/testing.h"

namespace verbs3 {
namespace {

// The slots of a file come to Begin() one after the other. If the first one
// gets no clear answer, the server may have started an upload that nobody can
// use or delete. The second slot must not add another one.
TEST(OnlyOneSlotTriesToStartTheUpload) {
  const TemporaryDirectory directory;
  const std::string path = directory.Write("file", "data");
  FakeStore store;
  store.set_faults([](const StoreRequest& /*request*/) {
    Fault accepted;
    accepted.reply = EmptyReply(202);
    return accepted;
  });
  const S3Config config = store.Config();
  S3Connection connection(&config, 0);
  const FileSet files = FileSet::OfFile(path);
  FileUpload upload(&files, &files.files()[0], S3Url{"bucket", "key"},
                    /*part_count=*/2);
  for (int slot = 0; slot < 2; ++slot) {
    EXPECT_ERROR(upload.Begin(connection), "cannot start a multipart upload");
  }
  EXPECT_EQ(store.Count("POST"), 1U);
}

}  // namespace
}  // namespace verbs3
