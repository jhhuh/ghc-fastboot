module Main where

import Control.DeepSeq (force)
import Control.Exception (evaluate)
import FastBoot (frozen)
import System.IO (hFlush, stdout)

-- Simulate an expensive computation
expensiveData :: IO [Int]
expensiveData = evaluate (force [1..10000])

main :: IO ()
main = do
  let xs = frozen "/tmp/bench-frozen.snap" expensiveData
  -- Force evaluation to ensure thaw is complete
  putStrLn (show (length xs))
  hFlush stdout
