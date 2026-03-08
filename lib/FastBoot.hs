module FastBoot
  ( frozen
  , snapshotHere
  ) where

-- | Freeze the result of an IO action. First run evaluates and snapshots
-- the closure graph. Subsequent runs restore from the snapshot file.
frozen :: FilePath -> IO a -> a
frozen _path _action = error "FastBoot.frozen: not yet implemented"

-- | Mark the snapshot point for process-level snapshot.
-- Everything before this call is captured at build time.
snapshotHere :: IO ()
snapshotHere = error "FastBoot.snapshotHere: not yet implemented"
