# Ledger rules used in Conway

This directory owns ledger predicates and effects, including inherited rules and
batched implementations.

## Ledger update undo

Pass one complete block, logical chunk or epoch of indexed changes to
[`process_updates`](ledger/dispatch.ipp). Each call returns one move-only record.
For example, after `start_epoch` the caller can submit all chunks in one request.

```cpp
auto undo = st.process_updates(update_scope_t::epoch, std::move(updates));
if (!valid)
    st.rollback(std::move(undo));
```

Keep records in application order and roll them back newest first. Epoch
transitions and VRF updates also return undo records. The validator groups
them with the ledger changes for the same chain segment. It keeps compressed
records in memory through the last contiguous validated point and the security
window. The latest validated checkpoint includes the security window. A target
inside a segment requires reapplying the retained prefix of that segment.
A deeper rollback replays stored blocks from genesis. A shortened branch can
also require this replay to replenish the window before saving a checkpoint.

`sync --max-undo-mib` sets the budget for retained compressed segments. The
default is 64 MiB per scheduler worker with a minimum of 1 GiB. Validation
pauses admission while earlier proofs finish. As with download admission, one
segment can exceed the budget alone. If the required window still exceeds the
budget across multiple segments, the import fails and preserves the previous
chain. Temporary encoding buffers are separate from this budget.

Each nonempty partition in `undo.utxos()` stores sorted keys in `del` and sorted
key/value pairs in `add`. A disk store can apply both lists without reading the current values.
Capture takes ownership of spent values during forward processing. For multiple
chunks, a merge uses one cursor per chunk per active worker so intermediate
outputs cancel inside the request. The [benchmark](../undo.bench.cpp) reports
median application time and the capacity of the retained UTXO buffers. The byte
count excludes other ledger changes and allocator overhead.

## Conway conformance

The [dataset command](../../../cli/test-ledger-dataset.cpp) writes one actual
outcome per case. The dataset's verifier reads the expectations. Use a fresh
output directory on each run. With a coverage build in the CI container and
the dataset checked out at `/ledger`, run

```sh
bash test/gen-coverage.sh --scope=ledger --build-dir=build \
  --out-dir=tmp/ledger-coverage cli -- \
  test-ledger-dataset /ledger/dataset/conway tmp/ledger-actual
python3 /ledger/scripts/verify.py /ledger/dataset/conway \
  --actual tmp/ledger-actual --implementation turbocardano --work tmp/ledger-report --preview
```

| Processing step | Shared implementation |
| --- | --- |
| Spending inputs, creating outputs, collateral returns and fees | [UTXOS](utxos/transition.hpp) and [collateral](utxo/collateral.hpp) |
| Conservation, deposits and fees | [Balance](utxo/balance.hpp), [deposit changes](deposits/change.hpp) and [fee environment](fees/environment.hpp) |
| Network, size and witness checks | [UTXO](utxo/validation.hpp) and [UTXOW](utxow/conway-validation.cpp) |
| Transaction events and certificate effects | [Collection](ledger/updates.ipp), [order](certs/order.ipp) and [Conway dispatch](ledger/conway.ipp) |

The validator stages changes in partitioned batches. Replay uses a per-case
UTxO and a Conway state shared across transactions in that case. The adapter
converts the abstract values and supplies the model's sizes, hashes, signature
verdict and Plutus verdict. A model value can supply an ADA mint or a policy on
any proposal. The native transaction types exclude those values by construction.
Coverage of those checks does not demonstrate rejection of malformed wire data.
Use native tests for codecs, reference joins, parallel batch application,
cryptographic verification and Plutus execution.

### Mainnet compatibility

The validator and dataset command follow the Haskell ledger for transactions
that a mainnet node must accept or reject. The verifier scores every case
against Agda. The verifier exits with status 1 on mismatches. CI treats CBOR,
Plutus and ledger conformance results as advisory and still publishes reports
and coverage. Unit test failures fail the build.

The protocol 10 corpus at `366c8986` has 88 differences in 23,753 cases.
These counts describe that run. CI does not exclude any cases.

| Rule | Production behavior | Difference from Agda | Cases |
| --- | --- | --- | ---: |
| [LEDGER](https://github.com/IntersectMBO/cardano-ledger/blob/a421952868e225edda780cc4b297c69a3843f1d0/eras/conway/impl/src/Cardano/Ledger/Conway/Rules/Ledger.hs#L425-L437) | GOV checks proposal return accounts and treasury recipients after CERTS. | [LEDGER-V](https://github.com/IntersectMBO/formal-ledger-specifications/blob/fdb12c13ab647f4d30959961a88c7f01869f25ef/src/Ledger/Conway/Specification/Ledger.lagda.md#L181-L185) uses the original reward account domain. | 8 |
| [UTXO](https://github.com/IntersectMBO/cardano-ledger/blob/a421952868e225edda780cc4b297c69a3843f1d0/eras/babbage/impl/src/Cardano/Ledger/Babbage/Rules/Utxo.hs#L222-L227) | Protocols 9 and 10 reject an input used for both spending and reference. From protocol 11, the Plutus V3 restriction applies. | [UTXOW](https://github.com/IntersectMBO/formal-ledger-specifications/blob/fdb12c13ab647f4d30959961a88c7f01869f25ef/src/Ledger/Conway/Specification/Utxow.lagda.md#L133-L150) restricts only Plutus V3. | 34 |
| [POOL](https://github.com/IntersectMBO/cardano-ledger/blob/a421952868e225edda780cc4b297c69a3843f1d0/eras/shelley/impl/src/Cardano/Ledger/Shelley/Rules/Pool.hs#L307-L324) | Retirement requires a registered pool and a future epoch at most `eMax` epochs away. | [POOL-retirepool](https://github.com/IntersectMBO/formal-ledger-specifications/blob/fdb12c13ab647f4d30959961a88c7f01869f25ef/src/Ledger/Conway/Specification/Certs.lagda.md#L505-L514) records retirement without these checks. All 46 cases involve unregistered pools. | 46 |

The epoch 556 mainnet proposal `BD488931…#0` registers its return credential
in the same transaction. The [regression test](../conway/rules.test.cpp)
checks that this succeeds and that deregistration takes effect immediately.
See `ledger/invalid/governance-00063` and `ledger/valid/governance-00441`.

An isolated ENACT input can add and remove the same committee credential.
[C++](enact/conway.cpp) follows [Agda](https://github.com/IntersectMBO/formal-ledger-specifications/blob/fdb12c13ab647f4d30959961a88c7f01869f25ef/src/Ledger/Conway/Specification/Enact.lagda.md#L162-L168)
and removes it. [Haskell ENACT](https://github.com/IntersectMBO/cardano-ledger/blob/a421952868e225edda780cc4b297c69a3843f1d0/eras/conway/impl/src/Cardano/Ledger/Conway/Rules/Enact.hs#L124-L134)
keeps it. Both implementations reject conflicting proposals in [GOV](gov/conway.cpp)
before they can reach ENACT on mainnet.

## Editing rules

- Shared rules retain their state classes, including `shelley::state` methods
  used by Conway. Keep one implementation.
- `.ipp` fragments compile inside their existing translation unit or class,
  retaining private types and inlining opportunities. Do not compile them separately.
- Rule families are ownership boundaries. Preserve fused preprocessing,
  partitioned joins and ordered state updates; avoid extra scans or barriers.
- Put predicates and substantive effects here. Keep codecs, storage, generic
  cryptography and the Plutus interpreter in their own modules.
- Era-entry translation lives in `../transition/`; historical version gates live
  beside their rules and in `compatibility/`.

## Coverage

Run these additional workloads from the repository root after building Coverage.

```sh
bash test/gen-coverage.sh --scope=ledger --out-dir=tmp/coverage-ledger test
bash test/gen-coverage.sh --scope=ledger --out-dir=tmp/coverage-ledger-sync cli -- \
  sync --max-slot=100000 tmp/sync-cov
```

The `coverage-ledger` CMake target uses the same generator and `COVERAGE_ARGS`.
Reports include HTML, `coverage.json`, `coverage.lcov` and `summary.txt`,
covering production `.cpp`, `.hpp` and `.ipp` files under this directory.
`sources.txt` lists selected sources; `run.txt` records the command, scope,
profile path and workload exit status.

Compare separate workloads because source filtering cannot identify which era
exercised inherited code. Branch counts measure execution. The dataset verifier
checks the transition result against Agda.
