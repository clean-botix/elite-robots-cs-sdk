// RtsiClient against a local TCP peer standing in for the robot's RTSI server. Needs no robot.
// - isReadAvailable() reports true only when a whole data package is buffered, reading each package's
//   length from its header without consuming it.
// - receiveData(recipe, read_newest = true) returns the newest data package without blocking on a late
//   one, skips other package types, and rejects a malformed header.
#include <gtest/gtest.h>

#include <boost/asio.hpp>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <string>
#include <thread>
#include <vector>

#include "EliteException.hpp"
#include "Rtsi/RtsiClient.hpp"

using boost::asio::ip::tcp;

namespace {

constexpr uint8_t kDataPackage = 'U';
constexpr uint8_t kTextMessage = 'M';
constexpr uint8_t kSetupOutputs = 'O';
constexpr uint8_t kRecipeId = 1;

// An RTSI package: 2-byte big-endian length (header included), 1-byte type, then the body.
std::vector<uint8_t> package(uint8_t type, const std::vector<uint8_t>& body) {
    const auto length = static_cast<uint16_t>(3 + body.size());
    std::vector<uint8_t> p;
    p.reserve(length);  // one allocation; also avoids a GCC 11 -Wstringop-overread false positive
    p.push_back(static_cast<uint8_t>(length >> 8));
    p.push_back(static_cast<uint8_t>(length & 0xFF));
    p.push_back(type);
    p.insert(p.end(), body.begin(), body.end());
    return p;
}

// A package of a given total length, filled with filler bytes.
std::vector<uint8_t> package(uint8_t type, uint16_t length) { return package(type, std::vector<uint8_t>(length - 3, 0xAB)); }

// A data package for the one-DOUBLE recipe: recipe id, then the value big-endian.
std::vector<uint8_t> data_package(double value) {
    uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof bits);
    std::vector<uint8_t> body{kRecipeId};
    for (int shift = 56; shift >= 0; shift -= 8) {
        body.push_back(static_cast<uint8_t>(bits >> shift));
    }
    return package(kDataPackage, body);
}

std::vector<uint8_t> concat(std::initializer_list<std::vector<uint8_t>> parts) {
    std::vector<uint8_t> all;
    for (const auto& p : parts) {
        all.insert(all.end(), p.begin(), p.end());
    }
    return all;
}

class RtsiClientLoopback : public ::testing::Test {
   protected:
    void SetUp() override {
        acceptor_.open(tcp::v4());
        acceptor_.set_option(tcp::acceptor::reuse_address(true));
        acceptor_.bind(tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), 0));
        acceptor_.listen();
        // The kernel completes the handshake from the backlog, so connect() returns before accept().
        ASSERT_TRUE(client_.connect("127.0.0.1", acceptor_.local_endpoint().port()));
        acceptor_.accept(peer_);
    }

    void TearDown() override {
        client_.disconnect();
        boost::system::error_code ec;
        peer_.close(ec);
    }

    // Send bytes from the peer and give loopback time to deliver them.
    void send(const std::vector<uint8_t>& bytes) {
        boost::asio::write(peer_, boost::asio::buffer(bytes));
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    // Set up a one-DOUBLE output recipe. The peer's reply is queued before the client asks; the client
    // reads it the same way.
    ELITE::RtsiRecipeSharedPtr setup_recipe() {
        const std::string types = "DOUBLE";
        std::vector<uint8_t> body{kRecipeId};
        body.insert(body.end(), types.begin(), types.end());
        send(package(kSetupOutputs, body));
        return client_.setupOutputRecipe({"timestamp"}, 250.0);
    }

    boost::asio::io_context io_;
    tcp::acceptor acceptor_{io_};
    tcp::socket peer_{io_};
    ELITE::RtsiClient client_;
};

using RtsiClientReadAvailable = RtsiClientLoopback;
using RtsiClientReceiveData = RtsiClientLoopback;

}  // namespace

TEST_F(RtsiClientReadAvailable, NothingBufferedIsNotAvailable) { EXPECT_FALSE(client_.isReadAvailable()); }

TEST_F(RtsiClientReadAvailable, AHeaderAloneIsNotAvailable) {
    const auto p = package(kDataPackage, 20);
    send({p.begin(), p.begin() + 3});
    EXPECT_FALSE(client_.isReadAvailable());
}

TEST_F(RtsiClientReadAvailable, ADataPackageOneByteShortIsNotAvailable) {
    const auto p = package(kDataPackage, 20);
    send({p.begin(), p.end() - 1});
    EXPECT_FALSE(client_.isReadAvailable());
}

TEST_F(RtsiClientReadAvailable, AWholeDataPackageIsAvailable) {
    send(package(kDataPackage, 20));
    EXPECT_TRUE(client_.isReadAvailable());
}

TEST_F(RtsiClientReadAvailable, CheckingDoesNotConsumeTheBytes) {
    send(package(kDataPackage, 20));
    EXPECT_TRUE(client_.isReadAvailable());
    EXPECT_TRUE(client_.isReadAvailable());
}

TEST_F(RtsiClientReadAvailable, TheLengthComesFromTheNextPackagesOwnHeader) {
    // 25 bytes buffered is enough for a 20-byte package, but not for this 40-byte one.
    const auto p = package(kDataPackage, 40);
    send({p.begin(), p.begin() + 25});
    EXPECT_FALSE(client_.isReadAvailable());
    send({p.begin() + 25, p.end()});
    EXPECT_TRUE(client_.isReadAvailable());
}

TEST_F(RtsiClientReadAvailable, ATextMessageAloneIsNotAvailable) {
    send(package(kTextMessage, 5));
    EXPECT_FALSE(client_.isReadAvailable());
}

TEST_F(RtsiClientReadAvailable, ATextMessageAheadOfAPartialDataPackageIsNotAvailable) {
    const auto data = package(kDataPackage, 20);
    send(concat({package(kTextMessage, 5), {data.begin(), data.begin() + 10}}));
    EXPECT_FALSE(client_.isReadAvailable());
}

TEST_F(RtsiClientReadAvailable, AWholeDataPackageBehindATextMessageIsAvailable) {
    send(concat({package(kTextMessage, 5), package(kDataPackage, 20)}));
    EXPECT_TRUE(client_.isReadAvailable());
}

TEST_F(RtsiClientReceiveData, ReadNewestReturnsTheLastOfTheBufferedDataPackages) {
    auto recipe = setup_recipe();
    send(concat({data_package(1.0), data_package(2.0)}));
    ASSERT_TRUE(client_.receiveData(recipe, true));
    double value = 0.0;
    ASSERT_TRUE(recipe->getValue("timestamp", value));
    EXPECT_DOUBLE_EQ(value, 2.0);
    EXPECT_FALSE(client_.isReadAvailable());
}

TEST_F(RtsiClientReceiveData, ReadNewestDoesNotWaitAfterATextMessageThatFollowsData) {
    auto recipe = setup_recipe();
    // Longer than a data package, so a guess from the last data package's length would read it.
    send(concat({data_package(1.0), package(kTextMessage, 40)}));
    const auto start = std::chrono::steady_clock::now();
    ASSERT_TRUE(client_.receiveData(recipe, true));
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(200));
}

TEST_F(RtsiClientReceiveData, AHeaderOnlyPackageIsSkipped) {
    auto recipe = setup_recipe();
    send(concat({package(kTextMessage, std::vector<uint8_t>{}), data_package(3.0)}));
    ASSERT_TRUE(client_.receiveData(recipe, true));
    double value = 0.0;
    ASSERT_TRUE(recipe->getValue("timestamp", value));
    EXPECT_DOUBLE_EQ(value, 3.0);
}

TEST_F(RtsiClientReceiveData, AHeaderShorterThanItselfThrows) {
    auto recipe = setup_recipe();
    send({0x00, 0x02, kDataPackage});
    EXPECT_TRUE(client_.isReadAvailable());  // reported, so the read below surfaces the error
    EXPECT_THROW(client_.receiveData(recipe, true), ELITE::EliteException);
}

int main(int argc, char** argv) {
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
