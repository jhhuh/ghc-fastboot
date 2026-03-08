module Main where

import qualified Data.Text as T
import qualified Data.Vector as V
import System.IO (hFlush, stdout)

-- Simulated expensive initialization
buildIndex :: IO (V.Vector T.Text)
buildIndex = do
  let entries = V.fromList [ T.pack (show i) | i <- [1..100000 :: Int] ]
  pure entries

main :: IO ()
main = do
  idx <- buildIndex
  putStrLn $ "index size: " <> show (V.length idx)
  hFlush stdout
