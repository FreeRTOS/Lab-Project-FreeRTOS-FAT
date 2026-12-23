/*
 * FreeRTOS+FAT
 * Copyright (C) 2026 Amazon.com, Inc. or its affiliates. All Rights Reserved.
 *
 * SPDX-License-Identifier: MIT
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy of
 * this software and associated documentation files (the "Software"), to deal in
 * the Software without restriction, including without limitation the rights to
 * use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of
 * the Software, and to permit persons to whom the Software is furnished to do so,
 * subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS
 * FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
 * COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
 * IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 * https://www.FreeRTOS.org
 * https://github.com/FreeRTOS
 *
 */

/*
 * Unit tests for long file name (LFN) parsing in ff_dir.c.
 *
 * The sequence number in byte 0 of an LFN entry comes from the disk. Its low
 * bits give the number of LFN entries in the name, which must be between 1
 * and 20 (FF_FAT_LFN_MAX_ENTRIES). The count sets how many entries are read
 * and where each part of the name is copied in FF_DirEnt_t::pcFileName, so
 * an out-of-range count, or a valid count whose name is longer than
 * ffconfigMAX_FILENAME, must neither write past pcFileName nor stall a
 * directory scan. These tests cover FF_FindFirst() / FF_FindNext(),
 * FF_GetEntry() and FF_FindEntryInDir().
 *
 * The library sources are compiled for real: each test lays out a small FAT16
 * volume in memory, mounts it with FF_Mount() and reads its root directory
 * through the library's own code. Only the locking layer is mocked.
 *
 * A long name that does not fit in pcFileName is listed cut to fit, but is
 * never matched by a lookup: FF_FindEntryInDir() compares the short name
 * instead, so a different name sharing the same prefix cannot reach it.
 *
 * This file is built three times, each with ffconfigLFN_SUPPORT: as
 * ff_dir_utest with 8-bit names, as ff_dir_utf8_utest with
 * ffconfigUNICODE_UTF8_SUPPORT, and as ff_dir_utf16_utest with
 * ffconfigUNICODE_UTF16_SUPPORT. The names used are ASCII, so the 8-bit and
 * UTF-8 builds expect the same results. The UTF-16 build stores names as FF_T_WCHAR,
 * which is wchar_t, and the library assumes it is 2 bytes. Where wchar_t is
 * 4 bytes (Linux, macOS) names read from the disk do not compare, so that
 * build checks only termination, error codes and memory bounds.
 */

#include <stdint.h>
#include <string.h>
#include <wchar.h>

#include "unity.h"

/* CMock generated mock for the locking layer. */
#include "mock_ff_locking.h"

/* The module under test (public API) and its types. */
#include "ff_headers.h"

/*-----------------------------------------------------------*/
/* Virtual FAT16 volume.                                      */
/*                                                            */
/* One sector per cluster, no partition table:                */
/*   sector 0     boot sector                                 */
/*   sector 1     FAT 1                                       */
/*   sector 2     FAT 2                                       */
/*   sector 3..6  root directory (64 entries)                 */
/*   sector 7..   data                                        */
/*-----------------------------------------------------------*/

#define TEST_SECTOR_SIZE         ( 512U )
#define TEST_CACHE_SECTORS       ( 8U )

#define TEST_RESERVED_SECTORS    ( 1U )
#define TEST_NUM_FATS            ( 2U )
#define TEST_SECTORS_PER_FAT     ( 1U )
#define TEST_ROOT_ENTRIES        ( 64U )
#define TEST_ROOT_SECTORS        ( ( TEST_ROOT_ENTRIES * 32U ) / TEST_SECTOR_SIZE )
#define TEST_NUM_CLUSTERS        ( 64U )

#define TEST_ROOT_SECTOR         ( TEST_RESERVED_SECTORS + ( TEST_NUM_FATS * TEST_SECTORS_PER_FAT ) )
#define TEST_DISK_SECTORS        ( TEST_ROOT_SECTOR + TEST_ROOT_SECTORS + TEST_NUM_CLUSTERS )

#define DIRENT_SIZE              ( 32U )

/* The short name used by every test file, and its first cluster. */
#define TEST_SHORT_NAME          "FILE    TXT"
#define TEST_FILE_CLUSTER        ( 5U )

/* The root path, the name the test file is looked up by, and the name a
 * directory scan lists it under (short names are listed in lower case). */
#if ( ffconfigUNICODE_UTF16_SUPPORT != 0 )
    #define TEST_ROOT_PATH        L"/"
    #define TEST_FILE_NAME        L"FILE.TXT"
    #define TEST_LISTED_NAME      L"file.txt"
    /* Names read from the disk only compare when wchar_t is 2 bytes. */
    #define TEST_NAMES_COMPARE    ( sizeof( FF_T_WCHAR ) == 2U )
#else
    #define TEST_ROOT_PATH        "/"
    #define TEST_FILE_NAME        "FILE.TXT"
    #define TEST_LISTED_NAME      "file.txt"
    #define TEST_NAMES_COMPARE    ( 1 )
#endif

/* Upper bound on FF_FindNext() calls in a scan. The root holds at most one
 * file, so a scan that has not ended after this many calls is stalled. */
#define TEST_MAX_FIND_CALLS    ( 8 )

static uint8_t ucVirtualDisk[ TEST_DISK_SECTORS * TEST_SECTOR_SIZE ];

static FF_Disk_t xTestDisk;

static int32_t prvReadBlocks( uint8_t * pucBuffer,
                              uint32_t ulSectorAddress,
                              uint32_t ulCount,
                              FF_Disk_t * pxDisk )
{
    ( void ) pxDisk;

    if( ( ulSectorAddress + ulCount ) > TEST_DISK_SECTORS )
    {
        return -1;
    }

    memcpy( pucBuffer,
            &ucVirtualDisk[ ulSectorAddress * TEST_SECTOR_SIZE ],
            ulCount * TEST_SECTOR_SIZE );

    return ( int32_t ) ulCount;
}

static int32_t prvWriteBlocks( uint8_t * pucBuffer,
                               uint32_t ulSectorAddress,
                               uint32_t ulCount,
                               FF_Disk_t * pxDisk )
{
    ( void ) pxDisk;

    if( ( ulSectorAddress + ulCount ) > TEST_DISK_SECTORS )
    {
        return -1;
    }

    memcpy( &ucVirtualDisk[ ulSectorAddress * TEST_SECTOR_SIZE ],
            pucBuffer,
            ulCount * TEST_SECTOR_SIZE );

    return ( int32_t ) ulCount;
}

static uint8_t * prvSector( uint32_t ulSectorNr )
{
    return &ucVirtualDisk[ ulSectorNr * TEST_SECTOR_SIZE ];
}

static uint8_t * prvRootEntry( uint32_t ulIndex )
{
    return prvSector( TEST_ROOT_SECTOR ) + ( ulIndex * DIRENT_SIZE );
}

static void prvPutShort( uint8_t * pucSector,
                         uint32_t ulOffset,
                         uint16_t usValue )
{
    pucSector[ ulOffset + 0 ] = ( uint8_t ) ( usValue & 0xFFU );
    pucSector[ ulOffset + 1 ] = ( uint8_t ) ( ( usValue >> 8 ) & 0xFFU );
}

/* Set a FAT16 entry in every FAT copy. */
static void prvSetFatEntry( uint32_t ulCluster,
                            uint16_t usValue )
{
    uint32_t ulFat;

    for( ulFat = 0; ulFat < TEST_NUM_FATS; ulFat++ )
    {
        uint8_t * pucFat = prvSector( TEST_RESERVED_SECTORS + ( ulFat * TEST_SECTORS_PER_FAT ) );
        prvPutShort( pucFat, ulCluster * 2U, usValue );
    }
}

/* Lay out an empty FAT16 volume: boot sector, two FATs and a root directory. */
static void prvBuildVolume( void )
{
    uint8_t * pucBoot = prvSector( 0 );

    memset( ucVirtualDisk, 0, sizeof( ucVirtualDisk ) );

    /* Jump instruction, so FF_PartitionSearch() treats sector 0 as a boot
     * sector rather than as an MBR. */
    pucBoot[ 0 ] = 0xEB;
    pucBoot[ 1 ] = 0x3C;
    pucBoot[ 2 ] = 0x90;

    prvPutShort( pucBoot, FF_FAT_BYTES_PER_SECTOR, TEST_SECTOR_SIZE );
    pucBoot[ FF_FAT_SECTORS_PER_CLUS ] = 1U;
    prvPutShort( pucBoot, FF_FAT_RESERVED_SECTORS, TEST_RESERVED_SECTORS );
    pucBoot[ FF_FAT_NUMBER_OF_FATS ] = TEST_NUM_FATS;
    prvPutShort( pucBoot, FF_FAT_ROOT_ENTRY_COUNT, TEST_ROOT_ENTRIES );
    prvPutShort( pucBoot, FF_FAT_16_TOTAL_SECTORS, TEST_DISK_SECTORS );
    pucBoot[ FF_FAT_MEDIA_TYPE ] = 0xF8U;
    prvPutShort( pucBoot, FF_FAT_16_SECTORS_PER_FAT, TEST_SECTORS_PER_FAT );
    pucBoot[ FF_FAT_MBR_SIGNATURE ] = 0x55U;
    pucBoot[ FF_FAT_MBR_SIGNATURE + 1 ] = 0xAAU;

    /* Reserved FAT entries 0 and 1, and the test file's single cluster. */
    prvSetFatEntry( 0U, 0xFFF8U );
    prvSetFatEntry( 1U, 0xFFFFU );
    prvSetFatEntry( TEST_FILE_CLUSTER, 0xFFFFU );
}

/* The standard LFN checksum of an 11-byte short name. */
static uint8_t prvShortNameChecksum( const uint8_t * pucShortName )
{
    uint8_t ucSum = 0;
    uint32_t i;

    for( i = 0; i < 11U; i++ )
    {
        ucSum = ( uint8_t ) ( ( ( ucSum & 1U ) ? 0x80U : 0U ) + ( ucSum >> 1 ) + pucShortName[ i ] );
    }

    return ucSum;
}

/*
 * Write one LFN entry at root index ulIndex with the given sequence byte. The
 * first ulChars of its 13 characters are 'A'. If fewer than 13, they are
 * followed by the name's terminating null and then 0xFFFF padding, as the
 * FAT specification lays out the last part of a name.
 */
static void prvWriteLfnEntryChars( uint32_t ulIndex,
                                   uint8_t ucSequence,
                                   uint32_t ulChars )
{
    static const uint8_t ucOffsets[ 13 ] =
    {
        1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30
    };
    uint8_t * pucEntry = prvRootEntry( ulIndex );
    uint32_t i;
    uint16_t usChar;

    memset( pucEntry, 0, DIRENT_SIZE );
    pucEntry[ FF_FAT_LFN_ORD ] = ucSequence;
    pucEntry[ FF_FAT_DIRENT_ATTRIB ] = FF_FAT_ATTR_LFN;
    pucEntry[ FF_FAT_LFN_CHECKSUM ] = prvShortNameChecksum( ( const uint8_t * ) TEST_SHORT_NAME );

    for( i = 0; i < 13U; i++ )
    {
        if( i < ulChars )
        {
            usChar = ( uint16_t ) 'A';
        }
        else if( i == ulChars )
        {
            usChar = 0x0000U;
        }
        else
        {
            usChar = 0xFFFFU;
        }

        prvPutShort( pucEntry, ucOffsets[ i ], usChar );
    }
}

/* Write one LFN entry whose 13 characters are all 'A'. */
static void prvWriteLfnEntry( uint32_t ulIndex,
                              uint8_t ucSequence )
{
    prvWriteLfnEntryChars( ulIndex, ucSequence, 13U );
}

/* Write the test file's short name entry at root index ulIndex. */
static void prvWriteShortEntry( uint32_t ulIndex )
{
    uint8_t * pucEntry = prvRootEntry( ulIndex );

    memset( pucEntry, 0, DIRENT_SIZE );
    memcpy( pucEntry, TEST_SHORT_NAME, 11 );
    pucEntry[ FF_FAT_DIRENT_ATTRIB ] = FF_FAT_ATTR_ARCHIVE;
    prvPutShort( pucEntry, FF_FAT_DIRENT_CLUS_LOW, TEST_FILE_CLUSTER );
    pucEntry[ FF_FAT_DIRENT_FILESIZE ] = 1U;
}

/*
 * A file whose only LFN entry carries ucSequence, followed by its short name
 * entry.
 */
static void prvWriteFileWithSequence( uint8_t ucSequence )
{
    prvWriteLfnEntry( 0U, ucSequence );
    prvWriteShortEntry( 1U );
}

/*
 * A well-formed file whose long name is ulLength 'A' characters (1 to 260),
 * followed by its short name entry.
 */
static void prvWriteFileWithNameLength( uint32_t ulLength )
{
    uint32_t ulEntries = ( ulLength + 12U ) / 13U;
    uint32_t ulEntry;

    /* LFN entries are stored last part first; the first one stored carries
     * the 0x40 "last entry" flag and the end of the name. */
    for( ulEntry = 0; ulEntry < ulEntries; ulEntry++ )
    {
        uint8_t ucSequence = ( uint8_t ) ( ulEntries - ulEntry );
        uint32_t ulChars = 13U;

        if( ulEntry == 0U )
        {
            ucSequence |= FF_FAT_LFN_LAST_ENTRY;
            ulChars = ulLength - ( ( ulEntries - 1U ) * 13U );
        }

        prvWriteLfnEntryChars( ulEntry, ucSequence, ulChars );
    }

    prvWriteShortEntry( ulEntries );
}

/*
 * A well-formed file with the longest name the sequence number allows: 20 LFN
 * entries of 13 characters, 260 characters in all, followed by its short name
 * entry. That is longer than ffconfigMAX_FILENAME (129).
 */
static void prvWriteFileWithLongestName( void )
{
    prvWriteFileWithNameLength( FF_FAT_LFN_MAX_ENTRIES * 13U );
}

static FF_IOManager_t * prvMountVolume( void )
{
    FF_CreationParameters_t xParameters;
    FF_IOManager_t * pxIOManager;
    FF_Error_t xError = FF_ERR_NONE;

    memset( &xParameters, 0, sizeof( xParameters ) );
    xParameters.ulMemorySize = TEST_CACHE_SECTORS * TEST_SECTOR_SIZE;
    xParameters.ulSectorSize = TEST_SECTOR_SIZE;
    xParameters.fnReadBlocks = prvReadBlocks;
    xParameters.fnWriteBlocks = prvWriteBlocks;
    xParameters.pxDisk = &xTestDisk;
    xParameters.pvSemaphore = NULL;
    xParameters.xBlockDeviceIsReentrant = pdTRUE;

    pxIOManager = FF_CreateIOManager( &xParameters, &xError );
    TEST_ASSERT_NOT_NULL( pxIOManager );

    memset( &xTestDisk, 0, sizeof( xTestDisk ) );
    xTestDisk.pxIOManager = pxIOManager;

    xError = FF_Mount( &xTestDisk, 0 );
    TEST_ASSERT_FALSE_MESSAGE( FF_isERR( xError ), "test volume did not mount" );
    TEST_ASSERT_EQUAL_UINT32( FF_T_FAT16, pxIOManager->xPartition.ucType );

    return pxIOManager;
}

/*-----------------------------------------------------------*/
/* A guarded FF_DirEnt_t to detect writes past the struct.    */
/*                                                            */
/* The guard is large because a bad copy can land well past   */
/* the struct: pcFileName holds ffconfigMAX_FILENAME wide     */
/* characters, and a write indexed in bytes rather than       */
/* elements reaches sizeof( FF_T_WCHAR ) times further.       */
/*-----------------------------------------------------------*/

#define GUARD_BYTES      ( 4096U )
#define GUARD_PATTERN    ( 0xA5U )

typedef struct
{
    FF_DirEnt_t xDirEnt;
    uint8_t ucGuard[ GUARD_BYTES ];
} GuardedDirEnt_t;

static GuardedDirEnt_t xGuarded;

static void prvInitGuard( void )
{
    memset( &xGuarded, 0, sizeof( xGuarded ) );
    memset( xGuarded.ucGuard, GUARD_PATTERN, GUARD_BYTES );
}

static int prvGuardIntact( void )
{
    uint32_t i;

    for( i = 0; i < GUARD_BYTES; i++ )
    {
        if( xGuarded.ucGuard[ i ] != GUARD_PATTERN )
        {
            return 0;
        }
    }

    return 1;
}

/*
 * Scan the root directory with FF_FindFirst() / FF_FindNext(). Return the
 * number of entries found, or -1 if the scan had not ended after
 * TEST_MAX_FIND_CALLS calls. The last entry found is left in xGuarded.
 */
static int prvScanRoot( FF_IOManager_t * pxIOManager )
{
    FF_DirEnt_t xEntry;
    FF_Error_t xError;
    int iFound = 0;
    int iCalls;

    memset( &xEntry, 0, sizeof( xEntry ) );
    xError = FF_FindFirst( pxIOManager, &xEntry, TEST_ROOT_PATH );

    for( iCalls = 0; iCalls < TEST_MAX_FIND_CALLS; iCalls++ )
    {
        if( FF_isERR( xError ) )
        {
            TEST_ASSERT_EQUAL( FF_ERR_DIR_END_OF_DIR, FF_GETERROR( xError ) );
            return iFound;
        }

        memcpy( &xGuarded.xDirEnt, &xEntry, sizeof( xEntry ) );
        iFound++;

        xError = FF_FindNext( pxIOManager, &xEntry );
    }

    return -1;
}

/* The last entry found was listed under the test file's short name. */
static void prvAssertShortName( void )
{
    #if ( ffconfigUNICODE_UTF16_SUPPORT != 0 )
        if( TEST_NAMES_COMPARE )
        {
            TEST_ASSERT_TRUE_MESSAGE( wcscmp( xGuarded.xDirEnt.pcFileName, TEST_LISTED_NAME ) == 0,
                                      "file not listed under its short name" );
        }
    #else
        TEST_ASSERT_EQUAL_STRING( TEST_LISTED_NAME, xGuarded.xDirEnt.pcFileName );
    #endif
}

/*
 * The last entry found holds a long name cut to fit pcFileName: in the UTF-16
 * build the terminator is in the last element.
 */
static void prvAssertTruncatedName( void )
{
    #if ( ffconfigUNICODE_UTF16_SUPPORT != 0 )
        TEST_ASSERT_EQUAL( 0, xGuarded.xDirEnt.pcFileName[ ffconfigMAX_FILENAME - 1 ] );
    #else
        TEST_ASSERT_EQUAL_size_t( ffconfigMAX_FILENAME - 1, strlen( xGuarded.xDirEnt.pcFileName ) );
    #endif
}

/* The last entry found holds a long name of ulLength characters. */
static void prvAssertNameLength( size_t xLength )
{
    #if ( ffconfigUNICODE_UTF16_SUPPORT != 0 )
        if( TEST_NAMES_COMPARE )
        {
            TEST_ASSERT_EQUAL_size_t( xLength, wcslen( xGuarded.xDirEnt.pcFileName ) );
        }
    #else
        TEST_ASSERT_EQUAL_size_t( xLength, strlen( xGuarded.xDirEnt.pcFileName ) );
    #endif
}

/*-----------------------------------------------------------*/
/* Unity fixtures.                                            */
/*-----------------------------------------------------------*/

void setUp( void )
{
    prvBuildVolume();
    prvInitGuard();

    /* The locking layer is irrelevant to directory parsing: let every call
     * pass through. FF_CreateEvents must report success so the I/O manager
     * is created. */
    FF_CreateEvents_IgnoreAndReturn( pdTRUE );
    FF_DeleteEvents_Ignore();
    FF_PendSemaphore_Ignore();
    FF_ReleaseSemaphore_Ignore();
    FF_BufferWait_IgnoreAndReturn( pdTRUE );
    FF_BufferProceed_Ignore();
    FF_Sleep_Ignore();
    FF_LockFAT_Ignore();
    FF_UnlockFAT_Ignore();
    FF_LockDirectory_Ignore();
    FF_UnlockDirectory_Ignore();
    FF_Has_Lock_IgnoreAndReturn( pdTRUE );
    FF_Assert_Lock_Ignore();
}

void tearDown( void )
{
}

/*-----------------------------------------------------------*/
/* FF_FindFirst() / FF_FindNext().                            */
/*-----------------------------------------------------------*/

/*
 * Baseline: a file with a valid one-entry long name is listed once.
 */
void test_FindNext_valid_lfn_is_listed( void )
{
    FF_IOManager_t * pxIOManager;

    prvWriteFileWithSequence( FF_FAT_LFN_LAST_ENTRY | 1U );
    pxIOManager = prvMountVolume();

    TEST_ASSERT_EQUAL_INT( 1, prvScanRoot( pxIOManager ) );
    TEST_ASSERT_EQUAL_UINT32( TEST_FILE_CLUSTER, xGuarded.xDirEnt.ulObjectCluster );

    ( void ) FF_DeleteIOManager( pxIOManager );
}

/*
 * A sequence number of zero would move the scan position back by one entry,
 * so the scan would read the same LFN entry forever. The entry must be
 * skipped and the file listed under its short name.
 */
void test_FindNext_zero_lfn_count_is_skipped( void )
{
    FF_IOManager_t * pxIOManager;

    prvWriteFileWithSequence( FF_FAT_LFN_LAST_ENTRY | 0U );
    pxIOManager = prvMountVolume();

    TEST_ASSERT_EQUAL_INT_MESSAGE( 1, prvScanRoot( pxIOManager ), "directory scan did not end" );
    TEST_ASSERT_EQUAL_UINT32( TEST_FILE_CLUSTER, xGuarded.xDirEnt.ulObjectCluster );
    prvAssertShortName();

    ( void ) FF_DeleteIOManager( pxIOManager );
}

/*
 * One past the largest valid count: the entry must be skipped and the file
 * listed under its short name.
 */
void test_FindNext_lfn_count_above_maximum_is_skipped( void )
{
    FF_IOManager_t * pxIOManager;

    prvWriteFileWithSequence( FF_FAT_LFN_LAST_ENTRY | ( FF_FAT_LFN_MAX_ENTRIES + 1U ) );
    pxIOManager = prvMountVolume();

    TEST_ASSERT_EQUAL_INT_MESSAGE( 1, prvScanRoot( pxIOManager ), "directory scan did not end" );
    TEST_ASSERT_EQUAL_UINT32( TEST_FILE_CLUSTER, xGuarded.xDirEnt.ulObjectCluster );
    prvAssertShortName();

    ( void ) FF_DeleteIOManager( pxIOManager );
}

/*
 * The largest count a sequence byte can hold (0x3F, with the 0x40 flag set):
 * the entry must be skipped and the file listed under its short name.
 */
void test_FindNext_largest_encodable_lfn_count_is_skipped( void )
{
    FF_IOManager_t * pxIOManager;

    prvWriteFileWithSequence( 0x7FU );
    pxIOManager = prvMountVolume();

    TEST_ASSERT_EQUAL_INT_MESSAGE( 1, prvScanRoot( pxIOManager ), "directory scan did not end" );
    TEST_ASSERT_EQUAL_UINT32( TEST_FILE_CLUSTER, xGuarded.xDirEnt.ulObjectCluster );
    prvAssertShortName();

    ( void ) FF_DeleteIOManager( pxIOManager );
}

/*
 * A valid 20-entry name is 260 characters, longer than pcFileName. The name
 * must be cut to fit, and nothing past pcFileName may be written.
 */
void test_FindFirst_longest_lfn_is_truncated( void )
{
    FF_IOManager_t * pxIOManager;
    FF_Error_t xError;

    prvWriteFileWithLongestName();
    pxIOManager = prvMountVolume();

    xError = FF_FindFirst( pxIOManager, &xGuarded.xDirEnt, TEST_ROOT_PATH );

    TEST_ASSERT_FALSE( FF_isERR( xError ) );
    TEST_ASSERT_EQUAL_UINT32( TEST_FILE_CLUSTER, xGuarded.xDirEnt.ulObjectCluster );
    prvAssertTruncatedName();
    TEST_ASSERT_TRUE_MESSAGE( prvGuardIntact(), "FF_DirEnt_t was written out of bounds" );

    ( void ) FF_DeleteIOManager( pxIOManager );
}

/*
 * A name whose last LFN entry ends with a terminating null and 0xFFFF
 * padding: the name is listed in full, and the padding is not copied.
 */
void test_FindFirst_lfn_with_padding_is_listed( void )
{
    FF_IOManager_t * pxIOManager;
    FF_Error_t xError;

    /* 10 entries: the last holds 8 characters, a null and 4 padding. */
    prvWriteFileWithNameLength( 125U );
    pxIOManager = prvMountVolume();

    xError = FF_FindFirst( pxIOManager, &xGuarded.xDirEnt, TEST_ROOT_PATH );

    TEST_ASSERT_FALSE( FF_isERR( xError ) );
    TEST_ASSERT_EQUAL_UINT32( TEST_FILE_CLUSTER, xGuarded.xDirEnt.ulObjectCluster );
    prvAssertNameLength( 125U );
    TEST_ASSERT_TRUE_MESSAGE( prvGuardIntact(), "FF_DirEnt_t was written out of bounds" );

    ( void ) FF_DeleteIOManager( pxIOManager );
}

/*
 * Boundary: a name of ffconfigMAX_FILENAME - 1 characters fits in pcFileName
 * and is listed in full.
 */
void test_FindFirst_lfn_at_limit_is_listed( void )
{
    FF_IOManager_t * pxIOManager;
    FF_Error_t xError;

    prvWriteFileWithNameLength( ffconfigMAX_FILENAME - 1 );
    pxIOManager = prvMountVolume();

    xError = FF_FindFirst( pxIOManager, &xGuarded.xDirEnt, TEST_ROOT_PATH );

    TEST_ASSERT_FALSE( FF_isERR( xError ) );
    TEST_ASSERT_EQUAL_UINT32( TEST_FILE_CLUSTER, xGuarded.xDirEnt.ulObjectCluster );
    prvAssertNameLength( ffconfigMAX_FILENAME - 1 );
    TEST_ASSERT_TRUE_MESSAGE( prvGuardIntact(), "FF_DirEnt_t was written out of bounds" );

    ( void ) FF_DeleteIOManager( pxIOManager );
}

/*-----------------------------------------------------------*/
/* FF_GetEntry() -> FF_PopulateLongDirent().                  */
/*-----------------------------------------------------------*/

/*
 * FF_GetEntry() on an LFN entry with a sequence number of zero must report
 * the entry as invalid.
 */
void test_GetEntry_zero_lfn_count_is_rejected( void )
{
    FF_IOManager_t * pxIOManager;
    FF_Error_t xError;

    prvWriteFileWithSequence( FF_FAT_LFN_LAST_ENTRY | 0U );
    pxIOManager = prvMountVolume();

    xError = FF_GetEntry( pxIOManager, 0U, pxIOManager->xPartition.ulRootDirCluster, &xGuarded.xDirEnt );

    TEST_ASSERT_TRUE( FF_isERR( xError ) );
    TEST_ASSERT_EQUAL( FF_ERR_DIR_INVALID_LFN_ENTRY, FF_GETERROR( xError ) );
    TEST_ASSERT_TRUE_MESSAGE( prvGuardIntact(), "FF_DirEnt_t was written out of bounds" );

    ( void ) FF_DeleteIOManager( pxIOManager );
}

/*
 * FF_GetEntry() on an LFN entry with the largest encodable count must report
 * the entry as invalid rather than copying 63 entries' worth of name.
 */
void test_GetEntry_largest_encodable_lfn_count_is_rejected( void )
{
    FF_IOManager_t * pxIOManager;
    FF_Error_t xError;

    prvWriteFileWithSequence( 0x7FU );
    pxIOManager = prvMountVolume();

    xError = FF_GetEntry( pxIOManager, 0U, pxIOManager->xPartition.ulRootDirCluster, &xGuarded.xDirEnt );

    TEST_ASSERT_TRUE( FF_isERR( xError ) );
    TEST_ASSERT_EQUAL( FF_ERR_DIR_INVALID_LFN_ENTRY, FF_GETERROR( xError ) );
    TEST_ASSERT_TRUE_MESSAGE( prvGuardIntact(), "FF_DirEnt_t was written out of bounds" );

    ( void ) FF_DeleteIOManager( pxIOManager );
}

/*
 * FF_GetEntry() on the first entry of a valid 20-entry name: the name must be
 * cut to fit pcFileName without writing past it.
 */
void test_GetEntry_longest_lfn_is_truncated( void )
{
    FF_IOManager_t * pxIOManager;
    FF_Error_t xError;

    prvWriteFileWithLongestName();
    pxIOManager = prvMountVolume();

    xError = FF_GetEntry( pxIOManager, 0U, pxIOManager->xPartition.ulRootDirCluster, &xGuarded.xDirEnt );

    TEST_ASSERT_FALSE( FF_isERR( xError ) );
    TEST_ASSERT_EQUAL_UINT32( TEST_FILE_CLUSTER, xGuarded.xDirEnt.ulObjectCluster );
    prvAssertTruncatedName();
    TEST_ASSERT_TRUE_MESSAGE( prvGuardIntact(), "FF_DirEnt_t was written out of bounds" );

    ( void ) FF_DeleteIOManager( pxIOManager );
}

/*-----------------------------------------------------------*/
/* FF_FindEntryInDir().                                       */
/*-----------------------------------------------------------*/

static uint32_t prvFindTestFile( FF_IOManager_t * pxIOManager,
                                 FF_Error_t * pxError )
{
    FF_FindParams_t xFindParams;

    memset( &xFindParams, 0, sizeof( xFindParams ) );
    xFindParams.ulDirCluster = pxIOManager->xPartition.ulRootDirCluster;

    return FF_FindEntryInDir( pxIOManager, &xFindParams, TEST_FILE_NAME, 0x00,
                              &xGuarded.xDirEnt, pxError );
}

/*
 * A one-entry long name: the end of pcFileName must be computed in elements,
 * not bytes, so the terminator written there stays inside the struct.
 */
void test_FindEntryInDir_valid_lfn_stays_in_bounds( void )
{
    FF_IOManager_t * pxIOManager;
    FF_Error_t xError = FF_ERR_NONE;

    prvWriteFileWithSequence( FF_FAT_LFN_LAST_ENTRY | 1U );
    pxIOManager = prvMountVolume();

    ( void ) prvFindTestFile( pxIOManager, &xError );

    TEST_ASSERT_FALSE( FF_isERR( xError ) );
    TEST_ASSERT_TRUE_MESSAGE( prvGuardIntact(), "FF_DirEnt_t was written out of bounds" );

    ( void ) FF_DeleteIOManager( pxIOManager );
}

/*
 * An LFN entry with a sequence number of zero is ignored, so the file is
 * still found by its short name.
 */
void test_FindEntryInDir_zero_lfn_count_falls_back_to_short_name( void )
{
    FF_IOManager_t * pxIOManager;
    FF_Error_t xError = FF_ERR_NONE;
    uint32_t ulCluster;

    prvWriteFileWithSequence( FF_FAT_LFN_LAST_ENTRY | 0U );
    pxIOManager = prvMountVolume();

    ulCluster = prvFindTestFile( pxIOManager, &xError );

    TEST_ASSERT_FALSE( FF_isERR( xError ) );

    if( TEST_NAMES_COMPARE )
    {
        TEST_ASSERT_EQUAL_UINT32( TEST_FILE_CLUSTER, ulCluster );
    }

    TEST_ASSERT_TRUE_MESSAGE( prvGuardIntact(), "FF_DirEnt_t was written out of bounds" );

    ( void ) FF_DeleteIOManager( pxIOManager );
}

/*
 * An LFN entry with the largest encodable count is ignored rather than used
 * to place 63 entries' worth of name, so the file is still found by its short
 * name and nothing past pcFileName is written.
 */
void test_FindEntryInDir_largest_encodable_lfn_count_falls_back_to_short_name( void )
{
    FF_IOManager_t * pxIOManager;
    FF_Error_t xError = FF_ERR_NONE;
    uint32_t ulCluster;

    prvWriteFileWithSequence( 0x7FU );
    pxIOManager = prvMountVolume();

    ulCluster = prvFindTestFile( pxIOManager, &xError );

    TEST_ASSERT_FALSE( FF_isERR( xError ) );

    if( TEST_NAMES_COMPARE )
    {
        TEST_ASSERT_EQUAL_UINT32( TEST_FILE_CLUSTER, ulCluster );
    }

    TEST_ASSERT_TRUE_MESSAGE( prvGuardIntact(), "FF_DirEnt_t was written out of bounds" );

    ( void ) FF_DeleteIOManager( pxIOManager );
}

/* Look up a name of xLength 'A' characters in the root directory. */
static uint32_t prvFindByLength( FF_IOManager_t * pxIOManager,
                                 size_t xLength,
                                 FF_Error_t * pxError )
{
    FF_FindParams_t xFindParams;

    #if ( ffconfigUNICODE_UTF16_SUPPORT != 0 )
        FF_T_WCHAR pcName[ FF_FAT_LFN_MAX_ENTRIES * 13U + 1U ];
    #else
        char pcName[ FF_FAT_LFN_MAX_ENTRIES * 13U + 1U ];
    #endif
    size_t x;

    for( x = 0; x < xLength; x++ )
    {
        pcName[ x ] = 'A';
    }

    pcName[ xLength ] = 0;

    memset( &xFindParams, 0, sizeof( xFindParams ) );
    xFindParams.ulDirCluster = pxIOManager->xPartition.ulRootDirCluster;

    return FF_FindEntryInDir( pxIOManager, &xFindParams, pcName, 0x00,
                              &xGuarded.xDirEnt, pxError );
}

/*
 * A valid 20-entry name is longer than pcFileName. Comparing it must not
 * write past pcFileName, and the file is still found by its short name.
 */
void test_FindEntryInDir_longest_lfn_falls_back_to_short_name( void )
{
    FF_IOManager_t * pxIOManager;
    FF_Error_t xError = FF_ERR_NONE;
    uint32_t ulCluster;

    prvWriteFileWithLongestName();
    pxIOManager = prvMountVolume();

    ulCluster = prvFindTestFile( pxIOManager, &xError );

    TEST_ASSERT_FALSE( FF_isERR( xError ) );

    if( TEST_NAMES_COMPARE )
    {
        TEST_ASSERT_EQUAL_UINT32( TEST_FILE_CLUSTER, ulCluster );
    }

    TEST_ASSERT_TRUE_MESSAGE( prvGuardIntact(), "FF_DirEnt_t was written out of bounds" );

    ( void ) FF_DeleteIOManager( pxIOManager );
}

/*
 * A long name that does not fit in pcFileName must not be matched by its
 * truncated copy. Otherwise a lookup of a different name that shares the same
 * first ffconfigMAX_FILENAME - 1 characters would reach this file.
 */
void test_FindEntryInDir_truncated_lfn_does_not_match( void )
{
    FF_IOManager_t * pxIOManager;
    FF_Error_t xError = FF_ERR_NONE;
    uint32_t ulCluster;

    prvWriteFileWithLongestName();
    pxIOManager = prvMountVolume();

    ulCluster = prvFindByLength( pxIOManager, ffconfigMAX_FILENAME - 1, &xError );

    TEST_ASSERT_FALSE( FF_isERR( xError ) );
    TEST_ASSERT_EQUAL_UINT32( 0U, ulCluster );
    TEST_ASSERT_TRUE_MESSAGE( prvGuardIntact(), "FF_DirEnt_t was written out of bounds" );

    ( void ) FF_DeleteIOManager( pxIOManager );
}

/*
 * Boundary: a long name of ffconfigMAX_FILENAME - 1 characters fits in
 * pcFileName, so it is matched by its long name.
 */
void test_FindEntryInDir_lfn_at_limit_matches( void )
{
    FF_IOManager_t * pxIOManager;
    FF_Error_t xError = FF_ERR_NONE;
    uint32_t ulCluster;

    prvWriteFileWithNameLength( ffconfigMAX_FILENAME - 1 );
    pxIOManager = prvMountVolume();

    ulCluster = prvFindByLength( pxIOManager, ffconfigMAX_FILENAME - 1, &xError );

    TEST_ASSERT_FALSE( FF_isERR( xError ) );

    if( TEST_NAMES_COMPARE )
    {
        TEST_ASSERT_EQUAL_UINT32( TEST_FILE_CLUSTER, ulCluster );
    }

    TEST_ASSERT_TRUE_MESSAGE( prvGuardIntact(), "FF_DirEnt_t was written out of bounds" );

    ( void ) FF_DeleteIOManager( pxIOManager );
}

/*
 * Boundary: a long name one character too long for pcFileName is not matched
 * by its first ffconfigMAX_FILENAME - 1 characters, but is still found by its
 * short name.
 */
void test_FindEntryInDir_lfn_over_limit_matches_only_short_name( void )
{
    FF_IOManager_t * pxIOManager;
    FF_Error_t xError = FF_ERR_NONE;
    uint32_t ulCluster;

    prvWriteFileWithNameLength( ffconfigMAX_FILENAME );
    pxIOManager = prvMountVolume();

    ulCluster = prvFindByLength( pxIOManager, ffconfigMAX_FILENAME - 1, &xError );

    TEST_ASSERT_FALSE( FF_isERR( xError ) );
    TEST_ASSERT_EQUAL_UINT32( 0U, ulCluster );

    ulCluster = prvFindTestFile( pxIOManager, &xError );

    TEST_ASSERT_FALSE( FF_isERR( xError ) );

    if( TEST_NAMES_COMPARE )
    {
        TEST_ASSERT_EQUAL_UINT32( TEST_FILE_CLUSTER, ulCluster );
    }

    TEST_ASSERT_TRUE_MESSAGE( prvGuardIntact(), "FF_DirEnt_t was written out of bounds" );

    ( void ) FF_DeleteIOManager( pxIOManager );
}
