// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/file_io.h"

#include <gtest/gtest.h>
#include <stdlib.h>  // NOLINT(modernize-deprecated-headers): mkdtemp is POSIX.

#include <cerrno>
#include <filesystem>
#include <fstream>
#include <ios>
#include <string>
#include <system_error>

#include "tiering/error.h"

namespace tiering {
namespace {

class FileIo : public ::testing::Test {
 protected:
  void SetUp() override {
    std::string name = (std::filesystem::temp_directory_path() / "file-io-XXXXXX").string();
    ASSERT_NE(::mkdtemp(name.data()), nullptr);
    dir_ = name;
  }

  void TearDown() override {
    if (!dir_.empty()) {
      std::error_code ignored;
      std::filesystem::remove_all(dir_, ignored);
    }
  }

  const std::filesystem::path& dir() const { return dir_; }

 private:
  std::filesystem::path dir_;
};

TEST_F(FileIo, ReadsRegularAndEmptyFilesAndRejectsDirectoryAndMissing) {
  const auto dir_res = read_file(dir());
  ASSERT_FALSE(dir_res.has_value());
  EXPECT_EQ(dir_res.error().kind, ErrorKind::kPermanent);
  EXPECT_EQ(dir_res.error().code, EISDIR);

  const auto missing = dir() / "missing";
  const auto missing_res = read_file(missing);
  ASSERT_FALSE(missing_res.has_value());
  EXPECT_EQ(missing_res.error().kind, ErrorKind::kNotFound);

  const auto empty_path = dir() / "empty.txt";
  {
    std::ofstream out(empty_path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(out.is_open());
  }
  const auto empty_res = read_file(empty_path);
  ASSERT_TRUE(empty_res.has_value()) << empty_res.error().message;
  EXPECT_EQ(*empty_res, "");

  const auto data_path = dir() / "data.txt";
  const std::string payload(100000, 'z');
  {
    std::ofstream out(data_path, std::ios::binary | std::ios::trunc);
    out << payload;
    ASSERT_TRUE(out.good());
  }
  const auto data_res = read_file(data_path);
  ASSERT_TRUE(data_res.has_value()) << data_res.error().message;
  EXPECT_EQ(*data_res, payload);
}

TEST_F(FileIo, RejectsNameWithZeroByteInsteadOfReadingItsBeginning) {
  const auto path = dir() / "cost.json";
  {
    std::ofstream out(path, std::ios::binary);
    out << "{}";
    ASSERT_TRUE(out.good());
  }
  const auto result = read_file(path.string() + std::string("\0suffix", 7));
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().kind, ErrorKind::kInvalid);
}

}  // namespace
}  // namespace tiering
