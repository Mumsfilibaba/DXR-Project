#include "Core/Memory/Memory.h"
#include "Core/Misc/CRC.h"

struct FCRC32Table
{
    constexpr FCRC32Table()
    {
        constexpr uint32 Polynomial = 0xEDB88320;
        for (uint32 Index = 0; Index < 256; Index++)
        {
            uint32 CRC = Index;
            for (uint32 Bit = 0; Bit < 8; Bit++)
            {
                CRC = (CRC >> 1) ^ ((CRC & 1) * Polynomial);
            }
            
            Table[0][Index] = CRC;
        }
        
        // Each further table carries a byte one more byte along, so eight bytes are summed with one lookup each
        for (int32 Index = 0; Index < 256; Index++)
        {
            for (int32 Slice = 1; Slice < 8; Slice++)
            {
                Table[Slice][Index] = (Table[Slice - 1][Index] >> 8) ^ Table[0][Table[Slice - 1][Index] & 0xFF];
            }
        }
    }
    
    uint32 Table[8][256];
};

uint32 CRC32::Generate(const void* Source, uint64 SourceSize, uint32 Previous)
{
    static constexpr FCRC32Table CRCTable;
    
    uint32 Result = ~Previous;

    // Eight bytes at a time, read as two little-endian words
    const uint8* Data = reinterpret_cast<const uint8*>(Source);
    for (; SourceSize >= 8; SourceSize -= 8, Data += 8)
    {
        uint32 Low  = 0;
        uint32 High = 0;
        Memory::Memcpy(&Low, Data, sizeof(Low));
        Memory::Memcpy(&High, Data + 4, sizeof(High));
        Low   ^= Result;
        Result = CRCTable.Table[7][Low & 0xFF] ^ CRCTable.Table[6][(Low >> 8) & 0xFF] ^ CRCTable.Table[5][(Low >> 16) & 0xFF] ^ CRCTable.Table[4][Low >> 24] ^
                 CRCTable.Table[3][High & 0xFF] ^ CRCTable.Table[2][(High >> 8) & 0xFF] ^ CRCTable.Table[1][(High >> 16) & 0xFF] ^ CRCTable.Table[0][High >> 24];
    }

    for (; SourceSize > 0; SourceSize--) 
    {
        Result = (Result >> 8) ^ CRCTable.Table[0][(Result & 0xFF) ^ *Data++];
    }

    return ~Result;
}
