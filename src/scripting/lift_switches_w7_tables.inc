    "function_named_delegate",   // flow tables: a function whose own name holds the word "delegate" is an ordinary function (off: refused as a delegate function)
    "tables_lea_constant",       // flow tables: a 32-bit lea from a register holding a constant holds one too, as the counter limits MSVC keeps in a register
    "listener_once",             // flow tables: a listener that counts its thread and never lets the thread count back starts `limit` threads in all
    "entry_init_checkpoint",     // flow tables: init_checkpoint's named starts are On Checkpoint entries
    "tables_full_start",         // flow tables: a function that starts elsewhere once its limit runs keeps that second start and its limit (off: refused)
    "tables_actor_name_parameter",   // flow tables: a Symbol parameter the module types `actorname` keeps that type (off: refused)
    "wait_until_number_test",    // WAIT_UNTIL: a decrement and borrow chain tests a number the condition loaded (off: UNEMITTED_TIMED)
    "op_divide_reload_then_tail",   // op_lift: a log block that reloads the dividend and then holds its own copy of the code after the divide (off: unlifted)
    "shuffle_single_exit",       // SHUFFLE: a step that only leaves by exit 0 and that save_graph lists is a Shuffle with one output (off: an exit stub)
    "entry_unrouted_step",       // flow facts: a start step that leads nowhere is a step of its own (off: refused, the exit table does not name it)
