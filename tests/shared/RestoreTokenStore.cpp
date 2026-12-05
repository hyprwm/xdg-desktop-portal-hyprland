#include "shared/RestoreTokenStore.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <unistd.h>

class RestoreTokenStore : public testing::Test {
  protected:
    void TearDown() override {
        std::filesystem::remove_all(m_dir);
    }

    const std::filesystem::path m_dir  = std::filesystem::temp_directory_path() / ("xdph-restore-token-test-" + std::to_string(getpid()));
    const std::filesystem::path m_path = m_dir / "tokens";

    const SRestoreData          m_window = {
        .appID         = "app",
        .type          = TYPE_WINDOW,
        .windowClass   = "firefox",
        .windowAddress = 0xFFFF'1234'5678'9ABCULL,
        .cursorMode    = HIDDEN,
        .persistMode   = 2,
    };
};

TEST_F(RestoreTokenStore, windowAddressSurvivesPersistence) {
    CRestoreTokenStore store(m_path);
    ASSERT_TRUE(store.persistentAvailable());

    const auto TOKEN = store.issue(m_window);
    ASSERT_TRUE(TOKEN);

    // a fresh store has to read the token back from disk
    const auto DATA = CRestoreTokenStore(m_path).consume(*TOKEN, "app");
    ASSERT_TRUE(DATA);
    EXPECT_EQ(DATA->windowClass, "firefox");
    EXPECT_EQ(DATA->windowAddress, m_window.windowAddress);
}

TEST_F(RestoreTokenStore, tokensWithoutWindowAddressRestore) {
    CRestoreTokenStore store(m_path);
    ASSERT_TRUE(store.persistentAvailable());

    auto unmapped          = m_window;
    unmapped.windowAddress = 0;

    const auto TOKEN = store.issue(unmapped);
    ASSERT_TRUE(TOKEN);

    const auto DATA = CRestoreTokenStore(m_path).consume(*TOKEN, "app");
    ASSERT_TRUE(DATA);
    EXPECT_EQ(DATA->windowAddress, 0);
}
