// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include <array>
#include <memory>
#include <string>
#include <vector>

#include "Common/CommonTypes.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/Hash.h"
#include "Common/IOFile.h"
#include "Core/Config/MainSettings.h"
#include "Core/HW/EXI/EXI_DeviceSD.h"
#include "Core/System.h"

using ExpansionInterface::CEXISD;

namespace
{
constexpr u64 MiB = 1024 * 1024;
constexpr u64 GiB = 1024 * MiB;
constexpr size_t BLOCK_SIZE = 512;

constexpr u8 CMD_GO_IDLE_STATE = 0;
constexpr u8 CMD_SEND_INTERFACE_COND = 8;
constexpr u8 CMD_SEND_CSD = 9;
constexpr u8 CMD_STOP_TRANSMISSION = 12;
constexpr u8 CMD_READ_SINGLE_BLOCK = 17;
constexpr u8 CMD_READ_MULTIPLE_BLOCK = 18;
constexpr u8 CMD_WRITE_SINGLE_BLOCK = 24;
constexpr u8 CMD_WRITE_MULTIPLE_BLOCK = 25;
constexpr u8 CMD_APP_CMD = 55;
constexpr u8 CMD_READ_OCR = 58;
constexpr u8 CMD_CRC_ON_OFF = 59;
constexpr u8 ACMD_SET_WR_BLK_ERASE_COUNT = 23;
constexpr u8 ACMD_SD_SEND_OP_COND = 41;

constexpr u32 HCS = 1 << 30;
constexpr u8 START_BLOCK = 0xfe;
constexpr u8 START_MULTI_BLOCK = 0xfc;
constexpr u8 STOP_TRAN = 0xfd;
constexpr u8 DATA_RESPONSE_ACCEPTED = 0x05;
}  // namespace

class EXIDeviceSDTest : public testing::Test
{
protected:
  EXIDeviceSDTest() : m_temp_dir(File::CreateTempDir()) {}

  ~EXIDeviceSDTest() override
  {
    m_device.reset();
    Config::Shutdown();
    if (!m_temp_dir.empty())
      File::DeleteDirRecursively(m_temp_dir);
  }

  void SetUp() override
  {
    ASSERT_FALSE(m_temp_dir.empty());
    Config::Init();
  }

  // Creates a (sparse) card image of the given size and inserts it into slot A
  void InsertCard(u64 size)
  {
    m_image_path = m_temp_dir + "/sd.raw";
    {
      File::IOFile image(m_image_path, "wb");
      ASSERT_TRUE(image.Resize(size));
    }
    Config::SetCurrent(Config::MAIN_SLOT_A_SD_CARD_PATH, m_image_path);
    m_device = std::make_unique<CEXISD>(Core::System::GetInstance(), 0);
  }

  void Write(u8 byte) { m_device->ImmWrite(u32{byte} << 24, 1); }
  u8 Read() { return static_cast<u8>(m_device->ImmRead(1) >> 24); }

  std::vector<u8> Read(size_t count)
  {
    std::vector<u8> result(count);
    for (u8& byte : result)
      byte = Read();
    return result;
  }

  void SendCommand(u8 command, u32 argument)
  {
    std::array<u8, 5> buffer = {static_cast<u8>(0x40 | command), static_cast<u8>(argument >> 24),
                                static_cast<u8>(argument >> 16), static_cast<u8>(argument >> 8),
                                static_cast<u8>(argument)};
    for (u8 byte : buffer)
      Write(byte);
    Write((Common::HashCrc7(buffer) << 1) | 1);
  }

  // Sends a command and returns the R1 response
  u8 Command(u8 command, u32 argument)
  {
    SendCommand(command, argument);
    return Read();
  }

  u8 AppCommand(u8 command, u32 argument)
  {
    EXPECT_EQ(Command(CMD_APP_CMD, 0), 0);
    return Command(command, argument);
  }

  // Runs the initialization sequence used by libogc and returns the OCR
  u32 Initialize(u32 op_cond_argument = HCS)
  {
    EXPECT_EQ(Command(CMD_GO_IDLE_STATE, 0), 0x01);

    EXPECT_EQ(Command(CMD_SEND_INTERFACE_COND, 0x1aa), 0x01);
    EXPECT_EQ(Read(4), (std::vector<u8>{0x00, 0x00, 0x01, 0xaa}));

    EXPECT_EQ(AppCommand(ACMD_SD_SEND_OP_COND, op_cond_argument), 0x00);

    EXPECT_EQ(Command(CMD_READ_OCR, 0), 0x00);
    const std::vector<u8> ocr = Read(4);
    return u32{ocr[0]} << 24 | u32{ocr[1]} << 16 | u32{ocr[2]} << 8 | ocr[3];
  }

  std::array<u8, 16> ReadCSD()
  {
    std::array<u8, 16> csd{};
    EXPECT_EQ(Command(CMD_SEND_CSD, 0), 0x00);
    EXPECT_EQ(Read(), START_BLOCK);
    for (u8& byte : csd)
      byte = Read();
    const std::vector<u8> crc = Read(2);
    EXPECT_EQ(u16(crc[0] << 8 | crc[1]), Common::HashCrc16(csd));
    return csd;
  }

  void WriteDataBlock(u8 token, const std::array<u8, BLOCK_SIZE>& data)
  {
    Write(token);
    for (u8 byte : data)
      Write(byte);
    const u16 crc = Common::HashCrc16(data);
    Write(static_cast<u8>(crc >> 8));
    Write(static_cast<u8>(crc));
    EXPECT_EQ(Read() & 0x1f, DATA_RESPONSE_ACCEPTED);
  }

  void WriteBlock(u32 argument, const std::array<u8, BLOCK_SIZE>& data)
  {
    EXPECT_EQ(Command(CMD_WRITE_SINGLE_BLOCK, argument), 0x00);
    WriteDataBlock(START_BLOCK, data);
  }

  // Multiple block write as done by libogc: ACMD23, CMD25, data blocks, stop token
  void WriteBlocks(u32 argument, const std::vector<std::array<u8, BLOCK_SIZE>>& blocks)
  {
    EXPECT_EQ(AppCommand(ACMD_SET_WR_BLK_ERASE_COUNT, static_cast<u32>(blocks.size())), 0x00);
    EXPECT_EQ(Command(CMD_WRITE_MULTIPLE_BLOCK, argument), 0x00);
    for (const auto& data : blocks)
      WriteDataBlock(START_MULTI_BLOCK, data);
    Write(STOP_TRAN);
    EXPECT_EQ(Read(), 0xff);  // Not busy
  }

  std::array<u8, BLOCK_SIZE> ReadBlock(u32 argument)
  {
    std::array<u8, BLOCK_SIZE> data{};
    EXPECT_EQ(Command(CMD_READ_SINGLE_BLOCK, argument), 0x00);
    EXPECT_EQ(Read(), START_BLOCK);
    for (u8& byte : data)
      byte = Read();
    const std::vector<u8> crc = Read(2);
    EXPECT_EQ(u16(crc[0] << 8 | crc[1]), Common::HashCrc16(data));
    return data;
  }

  // Closes the card (flushing its writes) and reads a block directly from the image
  std::array<u8, BLOCK_SIZE> ReadImage(u64 offset)
  {
    m_device.reset();
    std::array<u8, BLOCK_SIZE> data{};
    File::IOFile image(m_image_path, "rb");
    EXPECT_TRUE(image.Seek(offset, File::SeekOrigin::Begin));
    EXPECT_TRUE(image.ReadBytes(data.data(), data.size()));
    return data;
  }

  static std::array<u8, BLOCK_SIZE> TestPattern(u8 seed)
  {
    std::array<u8, BLOCK_SIZE> data{};
    for (size_t i = 0; i < data.size(); ++i)
      data[i] = static_cast<u8>(i * 7 + seed);
    return data;
  }

  std::unique_ptr<CEXISD> m_device;

private:
  std::string m_temp_dir;
  std::string m_image_path;
};

TEST(SDCardCRC, SpecificationVectors)
{
  // CMD0 and CMD8 (argument 0x1aa) with their well-known CRC7s 0x95 and 0x87
  constexpr std::array<u8, 5> cmd0 = {0x40, 0x00, 0x00, 0x00, 0x00};
  constexpr std::array<u8, 5> cmd8 = {0x48, 0x00, 0x00, 0x01, 0xaa};
  EXPECT_EQ((Common::HashCrc7(cmd0) << 1) | 1, 0x95);
  EXPECT_EQ((Common::HashCrc7(cmd8) << 1) | 1, 0x87);

  // 512 bytes of 0xff (SD specification, CRC16 example)
  std::array<u8, 512> block;
  block.fill(0xff);
  EXPECT_EQ(Common::HashCrc16(block), 0x7fa1);
}

TEST_F(EXIDeviceSDTest, SDSCInitialization)
{
  InsertCard(64 * MiB);

  const u32 ocr = Initialize();
  EXPECT_TRUE(ocr & (1u << 31));   // Power up done
  EXPECT_FALSE(ocr & (1u << 30));  // CCS: byte addressing

  const std::array<u8, 16> csd = ReadCSD();
  EXPECT_EQ(csd[0] >> 6, 0);  // CSD version 1.0
}

TEST_F(EXIDeviceSDTest, SDHCInitialization)
{
  InsertCard(8 * GiB);

  const u32 ocr = Initialize();
  EXPECT_TRUE(ocr & (1u << 31));  // Power up done
  EXPECT_TRUE(ocr & (1u << 30));  // CCS: block addressing

  const std::array<u8, 16> csd = ReadCSD();
  EXPECT_EQ(csd[0] >> 6, 1);  // CSD version 2.0
  const u32 c_size = u32{csd[7] & 0x3fu} << 16 | u32{csd[8]} << 8 | csd[9];
  EXPECT_EQ((u64{c_size} + 1) * 512 * 1024, 8 * GiB);
  EXPECT_EQ(csd[15], (Common::HashCrc7(csd.data(), 15) << 1) | 1);
}

TEST_F(EXIDeviceSDTest, SDHCRequiresHostCapacitySupport)
{
  InsertCard(8 * GiB);

  EXPECT_EQ(Command(CMD_GO_IDLE_STATE, 0), 0x01);
  // Without HCS the card has to stay in the idle state
  EXPECT_EQ(AppCommand(ACMD_SD_SEND_OP_COND, 0), 0x01);
  EXPECT_EQ(AppCommand(ACMD_SD_SEND_OP_COND, HCS), 0x00);
}

TEST_F(EXIDeviceSDTest, SDSCUsesByteAddresses)
{
  InsertCard(64 * MiB);
  Initialize();

  constexpr u32 sector = 3;
  const auto data = TestPattern(1);
  WriteBlock(sector * BLOCK_SIZE, data);

  EXPECT_EQ(ReadBlock(sector * BLOCK_SIZE), data);
  EXPECT_EQ(ReadImage(sector * BLOCK_SIZE), data);
}

TEST_F(EXIDeviceSDTest, SDHCUsesBlockAddressesBeyond4GiB)
{
  InsertCard(8 * GiB);
  Initialize();

  constexpr u64 offset = 5 * GiB;
  constexpr u32 sector = offset / BLOCK_SIZE;
  const auto data = TestPattern(2);
  WriteBlock(sector, data);

  EXPECT_EQ(ReadBlock(sector), data);
  EXPECT_EQ(ReadImage(offset), data);
}

TEST_F(EXIDeviceSDTest, MultipleBlockWrite)
{
  InsertCard(64 * MiB);
  Initialize();

  constexpr u32 sector = 8;
  const std::vector<std::array<u8, BLOCK_SIZE>> blocks = {TestPattern(3), TestPattern(4)};
  WriteBlocks(sector * BLOCK_SIZE, blocks);

  EXPECT_EQ(ReadBlock(sector * BLOCK_SIZE), blocks[0]);
  EXPECT_EQ(ReadBlock((sector + 1) * BLOCK_SIZE), blocks[1]);
}

TEST_F(EXIDeviceSDTest, CRCOnOffIsAccepted)
{
  InsertCard(64 * MiB);

  // libogc2 enables CRCs right after the reset and treats an illegal command error as fatal
  EXPECT_EQ(Command(CMD_GO_IDLE_STATE, 0), 0x01);
  EXPECT_EQ(Command(CMD_CRC_ON_OFF, 1) & 0x04, 0);
  Initialize();
}

TEST_F(EXIDeviceSDTest, MultipleBlockReadStoppedBetweenBlocks)
{
  InsertCard(64 * MiB);
  Initialize();
  WriteBlocks(0, {TestPattern(5), TestPattern(6)});

  // As done by libogc: read whole blocks, then stop
  EXPECT_EQ(Command(CMD_READ_MULTIPLE_BLOCK, 0), 0x00);
  for (u8 seed : {5, 6})
  {
    const auto expected = TestPattern(seed);
    EXPECT_EQ(Read(), START_BLOCK);
    EXPECT_EQ(Read(BLOCK_SIZE), std::vector<u8>(expected.begin(), expected.end()));
    Read(2);  // CRC
  }
  SendCommand(CMD_STOP_TRANSMISSION, 0);
  EXPECT_EQ(Read(), 0x00);  // R1
  EXPECT_EQ(Read(), 0x00);  // Busy
  EXPECT_EQ(Read(), 0xff);  // Ready

  EXPECT_EQ(ReadBlock(BLOCK_SIZE), TestPattern(6));
}

TEST_F(EXIDeviceSDTest, MultipleBlockReadStoppedInsideBlock)
{
  InsertCard(64 * MiB);
  Initialize();
  WriteBlocks(0, {TestPattern(7), TestPattern(8)});

  // As done by libogc2: the next block has already started when the stop command is sent
  EXPECT_EQ(Command(CMD_READ_MULTIPLE_BLOCK, 0), 0x00);
  EXPECT_EQ(Read(), START_BLOCK);
  Read(BLOCK_SIZE + 2);
  EXPECT_EQ(Read(), START_BLOCK);
  Read(9);
  SendCommand(CMD_STOP_TRANSMISSION, 0);
  EXPECT_EQ(Read(), 0x00);  // R1
  EXPECT_EQ(Read(), 0x00);  // Busy
  EXPECT_EQ(Read(), 0xff);  // Ready

  // The card must accept commands again right away
  EXPECT_EQ(ReadBlock(0), TestPattern(7));
}
