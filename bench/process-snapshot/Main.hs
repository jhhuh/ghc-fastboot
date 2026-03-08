module Main where

import FastBoot (snapshotHere, exitImmediately)
import System.IO (hFlush, stdout)

main :: IO ()
main = do
  restored <- snapshotHere "/tmp/test-process.snap"
  -- Everything below runs both on first run AND on restore
  putStrLn "hello from process snapshot"
  hFlush stdout
  -- After restore, hs_exit() hangs because the RTS's kernel resources
  -- (eventfd, timerfd) are invalid. Bypass it.
  if restored then exitImmediately else return ()
