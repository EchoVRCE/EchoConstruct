| Operator | Inputs | Gives |
|---|---|---|
| `AddNumbers` | `a`, `b` | a + b |
| `SubtractNumbers` | `a`, `b` | a - b |
| `MultiplyNumbers` | `a`, `b` | a * b |
| `DivideNumbers` | `a`, `b` | a / b |
| `SafeDivideNumbers` | `a`, `b` | a / b; a if b is 0 |
| `RoundNumber` | `a`, `b` | a to b decimal places, see below |
| `PowerNumber` | `a`, `b` | a to the whole power b, see below |
| `LerpNumber` | `start`, `end`, `blend` | (1 - blend) * start + blend * end |
| `MinNumber` | `a`, `b` | a if a < b, else b |
| `MaxNumber` | `a`, `b` | a if a > b, else b |
| `AbsNumber` | `value` | sign bit off |
| `NegateNumber` | `value` | sign bit turned round |
| `SineNumber` | `value` | see below |
| `InverseSqrtNumber` | `value` | see below |
| `AcosExpression` | `value` | see below |
| `AcosDegreesExpression` | `value` | the same * 57.29578 (bits 42652ee1) |
| `AddIntegers` | `a`, `b` | a + b |
| `SubtractIntegers` | `a`, `b` | a - b |
| `MultiplyIntegers` | `a`, `b` | a * b |
| `MultiplyHighInteger` | `a`, `b` | upper half of the 64-bit product |
| `BitwiseAndIntegers` | `a`, `b` | and |
| `BitwiseOrIntegers` | `a`, `b` | or |
| `BitwiseXorIntegers` | `a`, `b` | exclusive or |
| `ShiftLeftInteger` | `a`, `b` | a << (b & 31) |
| `ShiftRightInteger` | `a`, `b` | a >> (b & 31), sign kept |
| `ShiftRightUnsignedInteger` | `a`, `b` | a >> (b & 31), zeros come in |
| `GreaterNumber` | `a`, `b` | a > b |
| `GreaterOrEqualNumber` | `a`, `b` | a >= b |
| `LessNumber` | `a`, `b` | a < b |
| `LessOrEqualNumber` | `a`, `b` | a <= b |
| `EqualNumber` | `a`, `b` | a = b |
| `NotEqualNumber` | `a`, `b` | a not = b; true for not-a-number |
| `GreaterInteger` | `a`, `b` | a > b |
| `GreaterOrEqualInteger` | `a`, `b` | a >= b |
| `LessInteger` | `a`, `b` | a < b |
| `LessOrEqualInteger` | `a`, `b` | a <= b |
| `EqualInteger` | `a`, `b` | a = b |
| `NotEqualInteger` | `a`, `b` | a not = b |
| `GreaterUnsignedInteger` | `a`, `b` | a > b, both without sign |
| `GreaterOrEqualUnsignedInteger` | `a`, `b` | a >= b, both without sign |
| `LessUnsignedInteger` | `a`, `b` | a < b, both without sign |
| `LessOrEqualUnsignedInteger` | `a`, `b` | a <= b, both without sign |
| `EqualSymbol` | `a`, `b` | a = b |
| `NotEqualSymbol` | `a`, `b` | a not = b |
| `Not` | `value` | not |
| `And` | `a`, `b` | looks at b only if a is true |
| `Or` | `a`, `b` | looks at b only if a is false |
| `SelectNumber` | `condition`, `if true`, `if false` | looks at one of the two only |
| `SelectInteger` | `condition`, `if true`, `if false` | the same |
| `SelectBool` | `condition`, `if true`, `if false` | the same |
| `SelectSymbol` | `condition`, `if true`, `if false` | the same |
| `SelectText` | `condition`, `if true`, `if false` | the same |
| `SelectActor` | `condition`, `if true`, `if false` | the same |
| `ActorIsSet` | `value` | false for nothing and for ffffffffffffffff |
| `IntegerToNumber` | `value` | nearest real |
| `UnsignedIntegerToNumber` | `value` | the same, without sign |
| `NumberToInteger` | `value` | cut; -2147483648 if it doesn't fit or is not a number |
| `BoolToInteger` | `value` | 1 or 0 |
| `GameTime` |  | seconds since the session began |
| `FrameTime` |  | seconds since the last frame |
| `TimeSinceThreadSpawn` |  | seconds since the thread began |
| `TimeSinceThreadStart` |  | seconds since it arrived at its step |
| `GraphSeed` |  | the script's chance, low 32 bits |
| `ThreadStartTime` |  | microseconds of the arrival, low 32 bits |
| `ForLoopIndex` |  | which round, from 0 |
| `RandomInteger` | `low`, `high` | both ends included; low if high is below it |
| `inttostring` | `value_in`, `numleadingzeros` | decimal; filled up with zeros to so many digits |
| `realtostring` | `value_in`, `precision`, `minimumcharacters` | see below |
| `ConcatenateText` | `a`, `b` | a, then b |
| `CompareText` | `a`, `b` | -1, 0 or 1 at the first byte that differs, bytes with sign |
| `CompareTextIgnoreCase` | `a`, `b` | the same, A to Z as a to z |
| `TextLength` | `value` | letters, not bytes; one of 4 bytes counts as 4 |
| `TextFirstCharacter` | `value` | first byte, 0 if empty |
| `UppercaseText` | `value` | a to z as A to Z |
| `stringtosymbol` | `value_in` | name hash (section 1) |
| `inttosymbol` | `value_in` | name hash of the decimal text |
| `actortosymbol` | `value_in` | the actor's 64 bits |
| `Evaluate<X>Then<Y>`, X and Y each `Number`, `Integer`, `Bool`, `Symbol` or `Text` | `evaluate`, `value` | looks at the first, gives the second |
