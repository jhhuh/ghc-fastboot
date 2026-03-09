{-# LANGUAGE GHCForeignImportPrim #-}
{-# LANGUAGE MagicHash #-}
{-# LANGUAGE QuasiQuotes #-}
{-# LANGUAGE TemplateHaskell #-}
{-# LANGUAGE UnliftedFFITypes #-}
{-# LANGUAGE UnboxedTuples #-}
{-# LANGUAGE BangPatterns #-}

module FastBoot
  ( frozen
  , unsafeFrozen
  , snapshotHere
  , snapshotPoint
  , exitImmediately
  , allocHeapRegion
  ) where

import GHC.Exts (Addr#, Int#, Int(I#), Word#, Any, isTrue#, (==#), unsafeCoerce#, int2Word#)
import GHC.IO (IO(..))
import GHC.Ptr (Ptr(..))
import System.IO.Unsafe (unsafePerformIO)
import Foreign.C.String (withCString)
import Foreign.C.Types (CInt(..))
import System.Directory (doesFileExist)
import Language.Haskell.Inline.Cmm (include, verbatim)

-- ccall imports must come before TH splices that create a new declaration group
foreign import ccall "fastboot_snapshot_here"
  c_fastboot_snapshot_here :: Ptr a -> IO CInt

foreign import ccall "fastboot_snapshot_point"
  c_fastboot_snapshot_point :: IO ()

foreign import ccall "_exit"
  c_exit :: CInt -> IO ()

include "\"Cmm.h\""

verbatim
  "stg_freeze (P_ root, P_ path) {\
  \  W_ ret;\
  \  SAVE_THREAD_STATE();\
  \  (ret) = ccall fastboot_freeze_closure(MyCapability() \"ptr\", root \"ptr\", path \"ptr\");\
  \  LOAD_THREAD_STATE();\
  \  return (ret);\
  \}"

foreign import prim "stg_freeze"
  stg_freeze# :: Any -> Addr# -> Int#

verbatim
  "stg_thaw (P_ path) {\
  \  P_ root;\
  \  SAVE_THREAD_STATE();\
  \  (root) = ccall fastboot_thaw_closure(MyCapability() \"ptr\", path \"ptr\");\
  \  LOAD_THREAD_STATE();\
  \  return (root);\
  \}"

foreign import prim "stg_thaw"
  stg_thaw# :: Addr# -> Any  -- returns the root closure

verbatim
  "stg_alloc_heap_region (P_ root, W_ size_bytes) {\
  \  P_ result;\
  \  SAVE_THREAD_STATE();\
  \  (result) = ccall fastboot_alloc_heap_region(MyCapability() \"ptr\", root \"ptr\", size_bytes);\
  \  LOAD_THREAD_STATE();\
  \  return (result);\
  \}"

foreign import prim "stg_alloc_heap_region"
  stg_alloc_heap_region# :: Any -> Word# -> Any

{-# NOINLINE frozen #-}
-- | @frozen = unsafeFrozen@.
-- Currently no binary compatibility check is performed.
-- Will verify binary hash when implemented.
frozen :: FilePath -> IO a -> a
frozen = unsafeFrozen

{-# NOINLINE unsafeFrozen #-}
-- | Freeze/thaw without binary compatibility checks.
-- Assumes the snapshot was created by the same binary.
-- Fastest path: fixed VA + mmap CoW, zero relocations when possible.
unsafeFrozen :: FilePath -> IO a -> a
unsafeFrozen path action = unsafePerformIO $ do
  exists <- doesFileExist path
  if exists
    then do
      -- Restore from snapshot
      withCString path $ \(Ptr cpath#) -> do
        let root = stg_thaw# cpath#
        pure (unsafeCoerce# root)
    else do
      -- First run: evaluate and freeze
      result <- action
      withCString path $ \(Ptr cpath#) -> do
        let ret = stg_freeze# (unsafeCoerce# result) cpath#
        if isTrue# (ret ==# 0#)
          then pure result
          else error "FastBoot.unsafeFrozen: freeze failed"

-- | Returns True if restored from snapshot, False if just captured.
snapshotHere :: FilePath -> IO Bool
snapshotHere path = do
  withCString path $ \cpath -> do
    ret <- c_fastboot_snapshot_here cpath
    case ret of
      0 -> return False  -- captured
      1 -> return True   -- restored
      _ -> error "FastBoot.snapshotHere: snapshot failed"

-- | Bypass hs_exit() cleanup. Use after restore.
exitImmediately :: IO ()
exitImmediately = c_exit 0

-- | Transparent snapshot point.
snapshotPoint :: IO ()
snapshotPoint = c_fastboot_snapshot_point

-- | Copy a closure into a GC-traced heap region (allocGroup + oldest gen).
allocHeapRegion :: a -> Int -> IO a
allocHeapRegion val sizeBytes = IO $ \s ->
  let !(I# n) = sizeBytes
      result = stg_alloc_heap_region# (unsafeCoerce# val) (int2Word# n)
  in (# s, unsafeCoerce# result #)
