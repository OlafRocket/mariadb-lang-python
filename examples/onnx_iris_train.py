#!/usr/bin/env python3
"""Train the model of the example onnx_iris and print it as SQL.

The script runs outside the server. It trains a logistic regression on
the Iris data set, exports it to ONNX and prints the INSERT statements
of the example file `onnx_iris`: the model as a hex literal and the 150
rows of the data set.

Requires: scikit-learn, skl2onnx.

    pip install scikit-learn skl2onnx
    python3 onnx_iris_train.py > data.sql
"""

from skl2onnx import to_onnx
from skl2onnx.common.data_types import FloatTensorType
from sklearn.datasets import load_iris
from sklearn.linear_model import LogisticRegression

iris = load_iris()
species = [str(iris.target_names[t]) for t in iris.target]

model = LogisticRegression(max_iter=1000)
model.fit(iris.data, species)

# One input, "input": a float32 matrix of N rows and 4 columns.
# Two outputs: "label" (N strings) and "probabilities" (N x 3 floats).
# Without the option zipmap=False the probabilities are a list of
# dictionaries, which costs a Python object per row.
onnx_model = to_onnx(
    model,
    initial_types=[("input", FloatTensorType([None, 4]))],
    options={"zipmap": False},
    target_opset=17,
)
blob = onnx_model.SerializeToString()

print(f"-- Model: {len(blob)} bytes, "
      f"accuracy on the data set {model.score(iris.data, species):.4f}")
print("INSERT INTO models (name, model) VALUES")
print(f"    ('iris', x'{blob.hex()}');")
print()
print("INSERT INTO iris (sepal_len, sepal_wid, petal_len, petal_wid, species)"
      " VALUES")
rows = [
    f"    ({m[0]:.1f}, {m[1]:.1f}, {m[2]:.1f}, {m[3]:.1f}, '{s}')"
    for m, s in zip(iris.data, species)
]
print(",\n".join(rows) + ";")
