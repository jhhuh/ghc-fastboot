module Main where

import Control.DeepSeq (force)
import Control.Exception (evaluate)
import qualified Data.Text as T
import qualified Data.Vector as V
import FastBoot (frozen)
import System.IO (hFlush, stdout)
import System.Mem (performMajorGC)
import GHC.Clock (getMonotonicTimeNSec)

-- Expensive: build 1M-entry vector, each entry is a multi-word Text
buildIndex :: IO (V.Vector T.Text)
buildIndex = do
  let entries = V.fromList
        [ T.pack ("entry-" <> show i <> "-" <> replicate 20 (toEnum (65 + mod i 26)))
        | i <- [1..1000000 :: Int] ]
  evaluate (force entries)

main :: IO ()
main = do
  t0 <- getMonotonicTimeNSec
  let idx = frozen "/tmp/bench-mini-fzf-frozen-1M.snap" buildIndex
  -- Force thaw (WHNF) but don't access vector contents
  _ <- evaluate idx
  t1 <- getMonotonicTimeNSec
  let ms = fromIntegral (t1 - t0) / 1e6 :: Double
  putStrLn $ "thaw time: " <> show ms <> " ms"
  let len = V.length idx
  putStrLn $ "index size: " <> show len
  putStrLn $ "first: " <> show (idx V.! 0)
  putStrLn $ "last: " <> show (idx V.! (len - 1))
  hFlush stdout
  performMajorGC
  putStrLn $ "after GC mid: " <> show (idx V.! (len `div` 2))
  hFlush stdout
