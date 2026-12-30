    "op_port_copy_root",   // op_lift: an accessor that copies an engine output whole, which the data-edge lift could not name, roots as that output
    "op_real4_step_to_target",   // op_lift: NRadMath::StepToTarget over a four-lane value (a colour) lifts lane by lane, as the three-lane one does
    "expr_vector_input_from_variable",   // codegen: a vector variable fills an expression's vector input of its width, whole
    "op_signed_divide",    // op_lift: `cdq; idiv` lifts as idiv / irem, the signed 32-bit quotient and remainder
