"""Train the gesture classifier and report accuracy.

Run:  python train.py

Loads every data/<person>_<label>_<nnn>.npy, extracts 80 features per window
(features.py) and trains a Random Forest. Reports:
  1. 5-fold cross-validation accuracy (all people mixed)
  2. Cross-person accuracy: train on one person, test on the other
     (lower, and the honest number for your limitations section)
  3. Calibration: accuracy on the unseen person after adding N of their windows
  4. Confusion matrix  -> results/confusion_matrix.png
  5. Processing time per window + most important features
Saves the final model (trained on all data) to model.joblib and a text
summary to results/results.txt for the writeup.


"""
import glob
import os
import time
from collections import Counter

import joblib
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np
from sklearn.ensemble import RandomForestClassifier
from sklearn.metrics import ConfusionMatrixDisplay, accuracy_score, classification_report
from sklearn.model_selection import StratifiedKFold, cross_val_predict

from features import FEATURE_NAMES, features

LABELS = ["swipe_right", "swipe_left", "flick_up", "shake", "idle"]
# "circle" was dropped after testing: it was the least reliable gesture live.
# Its recordings stay in data/ but are skipped here.
os.makedirs("results", exist_ok=True)


def new_model():
    return RandomForestClassifier(n_estimators=200, random_state=0, n_jobs=-1)


# ------------------------------------------------------------ load
X, y, who = [], [], []
for path in sorted(glob.glob("data/*.npy")):
    parts = os.path.basename(path)[:-4].split("_")
    person, label = parts[0], "_".join(parts[1:-1])     # labels can contain "_"
    if label not in LABELS:
        continue
    X.append(features(np.load(path)))
    y.append(label)
    who.append(person)
X, y, who = np.array(X), np.array(y), np.array(who)
people = sorted(set(who))

lines = []
def report(s=""):
    print(s)
    lines.append(s)

report(f"Loaded {len(y)} windows, {X.shape[1]} features each")
for p in people:
    c = Counter(y[who == p])
    report(f"  {p}: " + ", ".join(f"{l} {c[l]}" for l in LABELS))

# ------------------------------------------------------------ 1. cross-validation
cv = StratifiedKFold(n_splits=5, shuffle=True, random_state=0)
pred = cross_val_predict(new_model(), X, y, cv=cv)
cv_acc = accuracy_score(y, pred)
report(f"\n1) 5-fold cross-validation accuracy: {cv_acc:.1%}")
report(classification_report(y, pred, labels=LABELS, digits=3))

fig, ax = plt.subplots(figsize=(7, 6))
ConfusionMatrixDisplay.from_predictions(y, pred, labels=LABELS, ax=ax, cmap="Blues",
                                        colorbar=False, xticks_rotation=45)
ax.set_title(f"5-fold CV confusion matrix (accuracy {cv_acc:.1%})")
fig.tight_layout()
fig.savefig("results/confusion_matrix.png", dpi=150)
report("   saved results/confusion_matrix.png")

# ------------------------------------------------------------ 2. cross-person
if len(people) >= 2:
    report("\n2) Cross-person accuracy (train on one person, test on the other):")
    for test_p in people:
        tr, te = who != test_p, who == test_p
        m = new_model().fit(X[tr], y[tr])
        p_te = m.predict(X[te])
        acc = accuracy_score(y[te], p_te)
        report(f"   train on {', '.join(p for p in people if p != test_p)} "
               f"-> test on {test_p}: {acc:.1%}")
        fig, ax = plt.subplots(figsize=(7, 6))
        ConfusionMatrixDisplay.from_predictions(y[te], p_te, labels=LABELS, ax=ax,
                                                cmap="Oranges", colorbar=False,
                                                xticks_rotation=45)
        ax.set_title(f"Unseen person: {test_p} ({acc:.1%})")
        fig.tight_layout()
        fig.savefig(f"results/confusion_unseen_{test_p}.png", dpi=150)

# ------------------------------------------------------------ 3. calibration (X-factor)
# Unseen person records only N windows per gesture; add them to the training
# set and test on the rest of their windows. Shows how fast the model adapts.
if len(people) >= 2:
    rng = np.random.default_rng(0)
    report("\n3) Calibration: unseen person adds N windows per gesture")
    for test_p in people:
        idx = np.where(who == test_p)[0]
        row = []
        for n in [0, 1, 3, 5, 10]:
            cal = [i for l in LABELS
                   for i in rng.choice(idx[y[idx] == l], n, replace=False)] if n else []
            rest = np.setdiff1d(idx, cal)
            tr = np.concatenate([np.where(who != test_p)[0], np.array(cal, dtype=int)])
            m = new_model().fit(X[tr], y[tr])
            row.append(f"N={n}: {accuracy_score(y[rest], m.predict(X[rest])):.1%}")
        report(f"   {test_p}: " + "   ".join(row))

# ------------------------------------------------------------ final model
model = new_model().fit(X, y)
joblib.dump({"model": model, "labels": LABELS}, "model.joblib")

t0 = time.perf_counter()
for _ in range(50):
    model.predict_proba(features(np.load(glob.glob("data/*.npy")[0]))[None, :])
ms = (time.perf_counter() - t0) / 50 * 1000
report(f"\n4) Processing time per window (features + prediction): {ms:.1f} ms")

imp = sorted(zip(model.feature_importances_, FEATURE_NAMES), reverse=True)[:10]
report("\n5) Top 10 features:")
for v, name in imp:
    report(f"   {name:20s} {v:.3f}")

report("\nSaved model.joblib (trained on all data)")
with open("results/results.txt", "w") as f:
    f.write("\n".join(lines) + "\n")
print("Saved results/results.txt")
