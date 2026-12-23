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
 * Unit tests for cluster chain walks in ff_fat.c.
 *
 * These tests cover FF_GetChainLength(), which follows a cluster chain read
 * from the disk until it finds an end-of-chain marker. A chain that loops back
 * on itself has no such marker, so the walk must be bounded by the number of
 * clusters in the partition. They also cover FF_InitEntryFetch(), which uses
 * the chain length for every directory except a FAT12/16 root.
 *
 * The library sources are compiled for real: each test lays out a small FAT16
 * volume in memory, mounts it with FF_Mount() and walks chains through the
 * library's own FAT reads. Only the locking layer is mocked.
 */

#include <stdint.h>
#include <string.h>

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
/*   sector 3     root directory (16 entries)                 */
/*   sector 4..   data, clusters 2 .. TEST_NUM_CLUSTERS + 1   */
/*-----------------------------------------------------------*/

#define TEST_SECTOR_SIZE         ( 512U )
#define TEST_CACHE_SECTORS       ( 8U )

#define TEST_RESERVED_SECTORS    ( 1U )
#define TEST_NUM_FATS            ( 2U )
#define TEST_SECTORS_PER_FAT     ( 1U )
#define TEST_ROOT_ENTRIES        ( 16U )
#define TEST_ROOT_SECTORS        ( 1U )
#define TEST_NUM_CLUSTERS        ( 64U )

#define TEST_FIRST_DATA_SECTOR \
    ( TEST_RESERVED_SECTORS + ( TEST_NUM_FATS * TEST_SECTORS_PER_FAT ) + TEST_ROOT_SECTORS )
#define TEST_DISK_SECTORS        ( TEST_FIRST_DATA_SECTOR + TEST_NUM_CLUSTERS )

/* The first and last cluster numbers FF_getFATEntry() will read. It rejects a
 * cluster number at or above ulNumClusters, so the longest chain it can walk
 * runs from cluster 2 to cluster TEST_NUM_CLUSTERS - 1. */
#define TEST_FIRST_CLUSTER       ( 2U )
#define TEST_LAST_CLUSTER        ( TEST_NUM_CLUSTERS - 1U )
#define TEST_LONGEST_CHAIN       ( TEST_LAST_CLUSTER - TEST_FIRST_CLUSTER + 1U )

#define FAT16_END_OF_CHAIN       ( 0xFFFFU )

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

    /* Reserved FAT entries 0 and 1. */
    prvSetFatEntry( 0U, 0xFFF8U );
    prvSetFatEntry( 1U, 0xFFFFU );
}

/* Link clusters ulFirst .. ulLast in order, ending with an end-of-chain marker. */
static void prvBuildLinearChain( uint32_t ulFirst,
                                 uint32_t ulLast )
{
    uint32_t ulCluster;

    for( ulCluster = ulFirst; ulCluster < ulLast; ulCluster++ )
    {
        prvSetFatEntry( ulCluster, ( uint16_t ) ( ulCluster + 1U ) );
    }

    prvSetFatEntry( ulLast, FAT16_END_OF_CHAIN );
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
    TEST_ASSERT_EQUAL_UINT32( TEST_NUM_CLUSTERS, pxIOManager->xPartition.ulNumClusters );

    return pxIOManager;
}

/*-----------------------------------------------------------*/
/* Unity fixtures.                                            */
/*-----------------------------------------------------------*/

void setUp( void )
{
    prvBuildVolume();

    /* The locking layer is irrelevant to chain walks: let every call pass
     * through. FF_CreateEvents must report success so the I/O manager is
     * created. */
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
/* Tests.                                                     */
/*-----------------------------------------------------------*/

/*
 * A short, well-formed chain: its length is the number of clusters in it.
 */
void test_GetChainLength_linear_chain_is_counted( void )
{
    FF_IOManager_t * pxIOManager;
    FF_Error_t xError = FF_ERR_NONE;
    uint32_t ulLength;

    prvBuildLinearChain( 2U, 4U );

    pxIOManager = prvMountVolume();

    ulLength = FF_GetChainLength( pxIOManager, 2U, NULL, &xError );

    TEST_ASSERT_FALSE( FF_isERR( xError ) );
    TEST_ASSERT_EQUAL_UINT32( 3U, ulLength );

    ( void ) FF_DeleteIOManager( pxIOManager );
}

/*
 * Boundary: the longest chain the FAT can hold must be counted rather than
 * rejected.
 */
void test_GetChainLength_longest_chain_is_counted( void )
{
    FF_IOManager_t * pxIOManager;
    FF_Error_t xError = FF_ERR_NONE;
    uint32_t ulLength;

    prvBuildLinearChain( TEST_FIRST_CLUSTER, TEST_LAST_CLUSTER );

    pxIOManager = prvMountVolume();

    ulLength = FF_GetChainLength( pxIOManager, TEST_FIRST_CLUSTER, NULL, &xError );

    TEST_ASSERT_FALSE( FF_isERR( xError ) );
    TEST_ASSERT_EQUAL_UINT32( TEST_LONGEST_CHAIN, ulLength );

    ( void ) FF_DeleteIOManager( pxIOManager );
}

/*
 * A cluster whose FAT entry points to itself never reaches an end-of-chain
 * marker. The walk must stop and report the chain as invalid.
 */
void test_GetChainLength_self_referencing_cluster_is_rejected( void )
{
    FF_IOManager_t * pxIOManager;
    FF_Error_t xError = FF_ERR_NONE;
    uint32_t ulLength;

    prvSetFatEntry( 2U, 2U );

    pxIOManager = prvMountVolume();

    ulLength = FF_GetChainLength( pxIOManager, 2U, NULL, &xError );

    TEST_ASSERT_EQUAL_UINT32( 0U, ulLength );
    TEST_ASSERT_TRUE( FF_isERR( xError ) );
    TEST_ASSERT_EQUAL( FF_ERR_FAT_INVALID_CLUSTER_CHAIN, FF_GETERROR( xError ) );

    ( void ) FF_DeleteIOManager( pxIOManager );
}

/*
 * A chain that loops back to an earlier cluster (2 -> 3 -> 4 -> 2) must also
 * be stopped and reported as invalid.
 */
void test_GetChainLength_chain_looping_back_is_rejected( void )
{
    FF_IOManager_t * pxIOManager;
    FF_Error_t xError = FF_ERR_NONE;
    uint32_t ulLength;

    prvSetFatEntry( 2U, 3U );
    prvSetFatEntry( 3U, 4U );
    prvSetFatEntry( 4U, 2U );

    pxIOManager = prvMountVolume();

    ulLength = FF_GetChainLength( pxIOManager, 2U, NULL, &xError );

    TEST_ASSERT_EQUAL_UINT32( 0U, ulLength );
    TEST_ASSERT_TRUE( FF_isERR( xError ) );
    TEST_ASSERT_EQUAL( FF_ERR_FAT_INVALID_CLUSTER_CHAIN, FF_GETERROR( xError ) );

    ( void ) FF_DeleteIOManager( pxIOManager );
}

/*
 * A loop at the end of the longest chain: every cluster is visited before the
 * walk starts repeating, so this is the case where the bound is reached last.
 */
void test_GetChainLength_loop_after_longest_chain_is_rejected( void )
{
    FF_IOManager_t * pxIOManager;
    FF_Error_t xError = FF_ERR_NONE;
    uint32_t ulLength;

    prvBuildLinearChain( TEST_FIRST_CLUSTER, TEST_LAST_CLUSTER );
    prvSetFatEntry( TEST_LAST_CLUSTER, ( uint16_t ) TEST_LAST_CLUSTER );

    pxIOManager = prvMountVolume();

    ulLength = FF_GetChainLength( pxIOManager, TEST_FIRST_CLUSTER, NULL, &xError );

    TEST_ASSERT_EQUAL_UINT32( 0U, ulLength );
    TEST_ASSERT_TRUE( FF_isERR( xError ) );
    TEST_ASSERT_EQUAL( FF_ERR_FAT_INVALID_CLUSTER_CHAIN, FF_GETERROR( xError ) );

    ( void ) FF_DeleteIOManager( pxIOManager );
}

/*-----------------------------------------------------------*/
/* FF_InitEntryFetch().                                       */
/*-----------------------------------------------------------*/

/*
 * A FAT16 root directory has no cluster chain: its cluster number is 1, and
 * FAT[1] is a reserved entry rather than a link. FAT[1] is 0x7FFF when the
 * "clean shutdown" bit is cleared, which is not an end-of-chain marker and is
 * not a valid cluster on this volume. The root's length must come from its
 * sector count, without walking FAT[1].
 */
void test_InitEntryFetch_fat16_root_ignores_fat1( void )
{
    FF_IOManager_t * pxIOManager;
    FF_FetchContext_t xContext;
    FF_Error_t xError;

    prvSetFatEntry( 1U, 0x7FFFU );

    pxIOManager = prvMountVolume();

    xError = FF_InitEntryFetch( pxIOManager, pxIOManager->xPartition.ulRootDirCluster, &xContext );

    TEST_ASSERT_FALSE( FF_isERR( xError ) );
    TEST_ASSERT_EQUAL_UINT32( TEST_ROOT_SECTORS, xContext.ulChainLength );
    TEST_ASSERT_EQUAL_UINT32( pxIOManager->xPartition.ulRootDirCluster, xContext.ulDirCluster );

    ( void ) FF_DeleteIOManager( pxIOManager );
}

/*
 * A subdirectory does have a cluster chain, so FF_InitEntryFetch() must still
 * walk it and report a chain that loops back on itself.
 */
void test_InitEntryFetch_looping_subdirectory_is_rejected( void )
{
    FF_IOManager_t * pxIOManager;
    FF_FetchContext_t xContext;
    FF_Error_t xError;

    prvSetFatEntry( 2U, 2U );

    pxIOManager = prvMountVolume();

    xError = FF_InitEntryFetch( pxIOManager, 2U, &xContext );

    TEST_ASSERT_TRUE( FF_isERR( xError ) );
    TEST_ASSERT_EQUAL( FF_ERR_FAT_INVALID_CLUSTER_CHAIN, FF_GETERROR( xError ) );

    ( void ) FF_DeleteIOManager( pxIOManager );
}
