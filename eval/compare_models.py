#!/usr/bin/env python3
"""Exploratory, not reported accuracy: the 20 deg rule vs a weighted sum (logistic
regression), nearest neighbours and a small MLP, each tested leave-one-person-out on
the trials that reach the fall checks in S1 and S2.

    python eval/compare_models.py        from the repo folder
Pure Python. Run from the safenet-wearable repo."""
import math, random, sys
from collections import Counter

sys.path.insert(0, "eval")
import arm_sweep as a, fill_results as fr

fs = fr.load_fall_session("tools")
ev = []
for sess in ("S1", "S2"):
    for r in a.load("results", sess, fs):
        if r.get("hang") is not None:
            r["session"] = sess
            ev.append(r)


def x_of(r, still=True):
    v = [math.log(max(r["score"], .01)), max(min(r["maxdrop"] if r["maxdrop"] is not None else 0, 400), -200),
         r["hang"], r["pre"]]
    return v + [min(r["still"], 3000)] if still else v


def scaler(X):
    n, d = len(X), len(X[0])
    mu = [sum(x[j] for x in X) / n for j in range(d)]
    sd = [math.sqrt(sum((x[j] - mu[j]) ** 2 for x in X) / n) or 1 for j in range(d)]
    return lambda x: [(x[j] - mu[j]) / sd[j] for j in range(d)]


def sig(z):
    return 1 / (1 + math.exp(-max(-30, min(30, z))))


def logreg(Z, y, l2=1.0, it=3000, lr=0.1):
    d = len(Z[0]); w = [0.0] * d; b = 0.0; n = len(Z)
    for _ in range(it):
        gw = [0.0] * d; gb = 0.0
        for z, t in zip(Z, y):
            e = sig(b + sum(wi * zi for wi, zi in zip(w, z))) - t
            for j in range(d):
                gw[j] += e * z[j]
            gb += e
        w = [wi - lr * (g + l2 * wi) / n for wi, g in zip(w, gw)]
        b -= lr * gb / n
    return lambda z: sig(b + sum(wi * zi for wi, zi in zip(w, z)))


def mlp(Z, y, hidden=6, l2=0.01, epochs=600, lr=0.05, seed=1):
    rnd = random.Random(seed); d = len(Z[0])
    W1 = [[rnd.gauss(0, 0.5) for _ in range(d)] for _ in range(hidden)]; b1 = [0.0] * hidden
    W2 = [rnd.gauss(0, 0.5) for _ in range(hidden)]; b2 = 0.0
    idx = list(range(len(Z)))
    for _ in range(epochs):
        rnd.shuffle(idx)
        for i in idx:
            z, t = Z[i], y[i]
            h = [math.tanh(b1[k] + sum(W1[k][j] * z[j] for j in range(d))) for k in range(hidden)]
            p = sig(b2 + sum(W2[k] * h[k] for k in range(hidden)))
            e = p - t
            for k in range(hidden):
                gh = e * W2[k] * (1 - h[k] ** 2)
                W2[k] -= lr * (e * h[k] + l2 * W2[k])
                for j in range(d):
                    W1[k][j] -= lr * (gh * z[j] + l2 * W1[k][j])
                b1[k] -= lr * gh
            b2 -= lr * e
    return lambda z: sig(b2 + sum(W2[k] * math.tanh(b1[k] + sum(W1[k][j] * z[j] for j in range(d)))
                                  for k in range(hidden)))


def knn(Z, y, k=7):
    data = list(zip(Z, y))
    return lambda z: sum(t for _, t in sorted((sum((p - q) ** 2 for p, q in zip(v, z)), t)
                                              for v, t in data)[:k]) / k


people = sorted({r["person"] for r in ev})
res = Counter()
for p in people:
    tr = [r for r in ev if r["person"] != p]; te = [r for r in ev if r["person"] == p]
    ytr = [1 if r["fall"] else 0 for r in tr]
    for tag, still in (("", True), (" (no stillness)", False)):
        s = scaler([x_of(r, still) for r in tr]); Ztr = [s(x_of(r, still)) for r in tr]
        models = {"weighted sum" + tag: logreg(Ztr, ytr), "nearest 7" + tag: knn(Ztr, ytr),
                  "MLP 6 hidden" + tag: mlp(Ztr, ytr)}
        for r in te:
            z = s(x_of(r, still))
            for name, m in models.items():
                res[(name, r["fall"], m(z) >= .5)] += 1
    for r in te:
        res[("rule 20 deg", r["fall"], a.alerts(r, 20))] += 1

nf = sum(r["fall"] for r in ev); nn = len(ev) - nf
print(f"events reaching the checks: {len(ev)} ({nf} falls, {nn} non-falls), people {people}, S1 + S2")
print(f"{'model':30} falls caught      false alarms")
for name in ("rule 20 deg", "weighted sum", "nearest 7", "MLP 6 hidden",
             "weighted sum (no stillness)", "nearest 7 (no stillness)", "MLP 6 hidden (no stillness)"):
    tp, fp = res[(name, True, True)], res[(name, False, True)]
    print(f"{name:30} {tp:3}/{nf} = {100*tp/nf:3.0f}%    {fp:3}/{nn} = {100*fp/nn:3.0f}%")
