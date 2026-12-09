# Python API reference

Generated from the source in `src/chronofence/` with mkdocstrings. Every public
class, method and function the package exports is documented here; anything named
with a leading underscore is internal and may change without notice.

The import surface is the `chronofence` package root:

```python
import chronofence
print(len(chronofence.__all__))   # 57 names
```

## Time

::: chronofence.time
    options:
      members:
        - Instant
        - parse_instant

## Clock and fence

::: chronofence.clock
    options:
      members:
        - Clock

::: chronofence.fence
    options:
      members:
        - Fence
        - Violation
        - use_fence
        - current_fence
        - active_fence

## Access journal

::: chronofence.journal
    options:
      members:
        - Journal
        - AccessEntry

## Schema and frames

::: chronofence.schema
    options:
      members:
        - Column
        - Schema
        - Frame
        - coerce_value

## Bitemporal store

::: chronofence.store
    options:
      members:
        - PITStore
        - PITView
        - TableDef
        - Row

## Universe

::: chronofence.universe
    options:
      members:
        - Universe
        - MembershipChange

## Corporate actions

::: chronofence.corporate
    options:
      members:
        - CorporateActions
        - Adjustment

## Ledger and replay

::: chronofence.ledger
    options:
      members:
        - Ledger
        - RunManifest
        - InputRef
        - Divergence
        - ReplayResult
        - build_manifest
        - digest_result
        - diff
        - code_identity
        - environment_identity

## Execution

::: chronofence.execution
    options:
      members:
        - Order
        - MarketEvent
        - Fill
        - FillModel
        - ImmediateModel
        - QueueModel
        - NoFillModel
        - FeeSchedule
        - check_fill_model
        - check_cost_model
        - default_cases

## Audits and findings

::: chronofence.audit
    options:
      members:
        - audit_store
        - audit_journal
        - audit_manifest
        - audit_inputs

::: chronofence.findings
    options:
      members:
        - Finding
        - Report

## Errors

::: chronofence.errors
    options:
      members:
        - ChronofenceError
        - LookaheadViolation
        - ImmutabilityError
        - ClockRegression
        - SchemaError
        - UnknownTableError
        - ConfigError

## Hashing and canonical form

::: chronofence.canonical
    options:
      members:
        - stable_hash
        - canonical_json
        - jsonable
        - short_hash

## Fixtures

::: chronofence.fixtures
    options:
      members:
        - demo_store
        - demo_sessions
        - DemoSpec
