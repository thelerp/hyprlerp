#include <helpers/AsyncDialogBox.hpp>

#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdlib>
#include <string>

TEST(AsyncDialogBox, buildDialogArgsBasicWithoutMetadata) {
    const auto args = CAsyncDialogBox::buildDialogArgs("Title", "Description text", {"Deny", "Allow"});
    const std::vector<std::string> expected = {"--title", "Title", "--text", "Description text", "--buttons", "Deny;Allow"};
    EXPECT_EQ(args, expected);
}

TEST(AsyncDialogBox, buildDialogArgsIncludesAllMetadataFlags) {
    const SAsyncDialogMetadata metadata{
        .kind    = "permission",
        .appName = "grim",
        .hint    = "Allow and remember persists for this session.",
    };

    const auto args = CAsyncDialogBox::buildDialogArgs("Permission Request", "grim wants to capture the screen.", {"Deny", "Allow and remember", "Allow once"}, metadata);
    const std::vector<std::string> expected = {
        "--title",
        "Permission Request",
        "--text",
        "grim wants to capture the screen.",
        "--buttons",
        "Deny;Allow and remember;Allow once",
        "--kind",
        "permission",
        "--app",
        "grim",
        "--hint",
        "Allow and remember persists for this session.",
    };
    EXPECT_EQ(args, expected);
}

TEST(AsyncDialogBox, buildDialogArgsOmitsEmptyMetadataFields) {
    const SAsyncDialogMetadata metadata{
        .kind    = "anr",
        .appName = "firefox",
        .hint    = "",
    };

    const auto args = CAsyncDialogBox::buildDialogArgs("App Not Responding", "firefox is not responding.", {"Terminate", "Wait"}, metadata);
    const std::vector<std::string> expected = {
        "--title",
        "App Not Responding",
        "--text",
        "firefox is not responding.",
        "--buttons",
        "Terminate;Wait",
        "--kind",
        "anr",
        "--app",
        "firefox",
    };
    EXPECT_EQ(args, expected);
}

TEST(AsyncDialogBox, buildDialogArgsHandlesSingleAndEmptyButtons) {
    const auto single = CAsyncDialogBox::buildDialogArgs("Safe Mode", "Crash detected.", {"Understood"}, SAsyncDialogMetadata{.kind = "safemode"});
    const std::vector<std::string> expectedSingle = {
        "--title",
        "Safe Mode",
        "--text",
        "Crash detected.",
        "--buttons",
        "Understood",
        "--kind",
        "safemode",
    };
    EXPECT_EQ(single, expectedSingle);

    const auto emptyButtons = CAsyncDialogBox::buildDialogArgs("Empty", "No buttons", {});
    const std::vector<std::string> expectedEmpty = {"--title", "Empty", "--text", "No buttons", "--buttons", ""};
    EXPECT_EQ(emptyButtons, expectedEmpty);
}

TEST(AsyncDialogBox, executableExistsRejectsEmptyRelativeAndDirectories) {
    EXPECT_FALSE(CAsyncDialogBox::executableExists(""));
    EXPECT_FALSE(CAsyncDialogBox::executableExists("./lerp-dialog"));
    EXPECT_FALSE(CAsyncDialogBox::executableExists("bin/lerp-dialog"));
    EXPECT_FALSE(CAsyncDialogBox::executableExists("/tmp"));
    EXPECT_FALSE(CAsyncDialogBox::executableExists("/nonexistent/path/to/lerp-dialog"));
}

TEST(AsyncDialogBox, executableExistsChecksAbsoluteRegularExecutableFile) {
    std::string tmpl = "/tmp/hyprlerp-dialog-test-XXXXXX";
    const int   fd   = ::mkstemp(tmpl.data());
    ASSERT_GE(fd, 0);
    ::close(fd);

    // Non-executable regular file must be rejected.
    ASSERT_EQ(::chmod(tmpl.c_str(), 0600), 0);
    EXPECT_FALSE(CAsyncDialogBox::executableExists(tmpl));

    // Executable regular file must be accepted.
    ASSERT_EQ(::chmod(tmpl.c_str(), 0700), 0);
    EXPECT_TRUE(CAsyncDialogBox::executableExists(tmpl));

    ::unlink(tmpl.c_str());
}
