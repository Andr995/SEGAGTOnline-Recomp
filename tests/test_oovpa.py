import random
import unittest

from tools.oovpa_match import matches


class SignatureSearch(unittest.TestCase):
    def test_boundaries_and_overlaps(self):
        image = b"aaaaaaa"
        self.assertEqual(list(matches(image, 1, 6, {1: 97, 2: 97})), [1, 2, 3])
        self.assertEqual(list(matches(image, 1, 3, {2: 97})), [])

    def test_matches_exhaustive_search(self):
        rng = random.Random(5659)
        for _ in range(500):
            image = bytearray(rng.randrange(4) for _ in range(100))
            pairs = {k: rng.randrange(4) for k in rng.sample(range(14), rng.randint(1, 7))}
            lo, hi = sorted(rng.sample(range(101), 2))
            expected = [i for i in range(lo, hi - max(pairs))
                        if all(image[i+k] == v for k, v in pairs.items())]
            self.assertEqual(list(matches(image, lo, hi, pairs)), expected)
