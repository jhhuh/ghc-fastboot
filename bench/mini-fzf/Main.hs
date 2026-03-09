module Main where

import Control.DeepSeq (force)
import Control.Exception (evaluate)
import qualified Data.Text as T
import qualified Data.Vector as V
import System.IO (hFlush, stdout)
import GHC.Clock (getMonotonicTimeNSec)

-- Same expensive initialization as frozen version
buildIndex :: IO (V.Vector T.Text)
buildIndex = do
  let entries = V.fromList
        [ T.pack ("entry-" <> show i <> "-" <> replicate 20 (toEnum (65 + mod i 26)))
        | i <- [1..1000000 :: Int] ]
  evaluate (force entries)

main :: IO ()
main = do
  t0 <- getMonotonicTimeNSec
  idx <- buildIndex
  len <- evaluate (V.length idx)
  first <- evaluate (idx V.! 0)
  last_ <- evaluate (idx V.! (len - 1))
  t1 <- getMonotonicTimeNSec
  let ms = fromIntegral (t1 - t0) / 1e6 :: Double
  putStrLn $ "index size: " <> show len
  putStrLn $ "first: " <> show first
  putStrLn $ "last: " <> show last_
  putStrLn $ "time: " <> show ms <> " ms"
  hFlush stdout
