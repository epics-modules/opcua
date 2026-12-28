# Record Types

## Standard Record Types

The following standard EPICS record types are supported:

| Record Type                 | Support |
| :-------------------------- | :------ |
| `ai` / `ao`                 | Analog input/output |
| `bi` / `bo`                 | Binary input/output |
| `longin` / `longout`        | 32-bit integer |
| `int64in` / `int64out`      | 64-bit integer (added in v0.4.0) |
| `mbbi` / `mbbo`             | Multi-bit binary input/output (enum) |
| `mbbiDirect` / `mbboDirect` | Multi-bit binary direct |
| `stringin` / `stringout`    | String data |
| `lsi` / `lso`               | Long string data |
| `waveform` / `aai` / `aao`  | Array data |

:::{note}
The `int64in` / `int64out` records and 64-bit integer arrays
require EPICS Base >= 3.16.1.

The states of `mbbi` / `mbbo` records can be read from the server
(see [Enumerations](record-configuration-enums)).
:::

## Custom Record Types

* `opcuaItem`:
  Used for structured data *(added in v0.3.0)*.
* `opcuaMethod`:
  Used for calling methods *(added in v0.12.0 as a technical preview)*,
  see
  [EPICS Records for Method Calls](../how-to/record_configuration_method.md).

:::{note}
An application that includes the module's `devOpcua.dbd` directly
(instead of `opcua.dbd`) needs to include `opcuaMethodRecord.dbd` as well.
:::
