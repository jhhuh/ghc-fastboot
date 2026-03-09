module Main where

import FastBoot (snapshotPoint)
import System.IO (hFlush, stdout)

main :: IO ()
main = do
  -- First run: captures process, writes <basename>.fastboot.snap, exits.
  -- Subsequent runs (with sidecar or embedded snapshot): no-op.
  snapshotPoint
  putStrLn "hello from process snapshot"
  hFlush stdout
