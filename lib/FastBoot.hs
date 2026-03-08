{-# LANGUAGE GHCForeignImportPrim #-}
{-# LANGUAGE MagicHash #-}
{-# LANGUAGE QuasiQuotes #-}
{-# LANGUAGE TemplateHaskell #-}
{-# LANGUAGE UnliftedFFITypes #-}
{-# LANGUAGE UnboxedTuples #-}

module FastBoot
  ( frozen
  , snapshotHere
  ) where

import GHC.Exts (Addr#, Int#, Any, isTrue#, (==#), unsafeCoerce#)
import GHC.Ptr (Ptr(..))
import System.IO.Unsafe (unsafePerformIO)
import Foreign.C.String (withCString)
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

-- | Process-level snapshot point (milestone 3).
snapshotHere :: IO ()
snapshotHere = error "FastBoot.snapshotHere: not yet implemented (milestone 3)"
