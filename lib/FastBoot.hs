{-# LANGUAGE GHCForeignImportPrim #-}
{-# LANGUAGE MagicHash #-}
{-# LANGUAGE QuasiQuotes #-}
{-# LANGUAGE TemplateHaskell #-}
{-# LANGUAGE UnliftedFFITypes #-}
{-# LANGUAGE UnboxedTuples #-}

module FastBoot
  ( frozen
  , snapshotHere
  , exitImmediately
  ) where

import GHC.Exts (Addr#, Int#, Any, isTrue#, (==#), unsafeCoerce#)
import GHC.Ptr (Ptr(..))
import System.IO.Unsafe (unsafePerformIO)
import Foreign.C.String (withCString)
import Foreign.C.Types (CInt(..))
import System.Directory (doesFileExist)
import Language.Haskell.Inline.Cmm (include, verbatim)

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

{-# NOINLINE frozen #-}
-- | Freeze the result of an IO action.
-- First call: evaluates action, snapshots result's closure graph to file.
-- Subsequent calls: restores from file.
frozen :: FilePath -> IO a -> a
frozen path action = unsafePerformIO $ do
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
          else error "FastBoot.frozen: freeze failed"

-- | Process-level snapshot point.
-- First run: captures all writable process memory to a snapshot file,
-- then continues execution normally.
-- Subsequent runs (with embedded snapshot): execution resumes here,
-- skipping hs_init() and everything before this call.
--
-- Usage:
--   1. Build your program with snapshotHere early in main
--   2. Run it once to generate the snapshot file
--   3. Embed the snapshot: fastboot-embed <exe> <snapshot>
--   4. Subsequent runs skip RTS init and resume at snapshotHere
-- | Returns True if restored from snapshot, False if just captured.
snapshotHere :: FilePath -> IO Bool
snapshotHere path = do
  withCString path $ \cpath -> do
    ret <- c_fastboot_snapshot_here cpath
    case ret of
      0 -> return False  -- captured
      1 -> return True   -- restored
      _ -> error "FastBoot.snapshotHere: snapshot failed"

-- | Call after all work is done in a restored process.
-- hs_exit() hangs after restore because the RTS's kernel resources
-- (eventfd, timerfd, epoll) are invalid. This bypasses cleanup.
exitImmediately :: IO ()
exitImmediately = c_exit 0

foreign import ccall "fastboot_snapshot_here"
  c_fastboot_snapshot_here :: Ptr a -> IO CInt

foreign import ccall "_exit"
  c_exit :: CInt -> IO ()
