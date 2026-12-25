// Friendly wrapper around the WebAssembly module's flat C interface.
async function openSim(base64) {
  const M = await createSim();
  const str = p => M.UTF8ToString(p);
  const sim = {
    hz: 25e6,
    load(bytes) {
      const p = M._malloc(bytes.length);
      M.HEAPU8.set(bytes, p);
      const error = str(M._sim_load(p, bytes.length));
      M._free(p);
      return error;
    },
    loadBase64(b64) { return sim.load(Uint8Array.from(atob(b64), c => c.charCodeAt(0))); },
    reset: () => M._sim_reset(),
    run: cycles => M._sim_run(cycles >>> 0) >>> 0,
    step: () => M._sim_step(),
    status: () => ['running', 'bkpt', 'lockup', 'exit', 'breakpoint'][M._sim_status()],
    exitCode: () => M._sim_exit_code(),
    reg: i => M._sim_reg(i) >>> 0,
    sleeping: () => !!M._sim_sleeping(),
    cycles: () => M._sim_cycles(),
    instructions: () => M._sim_instructions(),
    exceptions: () => M._sim_exceptions(),
    tailChains: () => M._sim_tail_chains(),
    leds: () => M._sim_leds(),
    excState: e => M._sim_exc_state(e),
    peek: addr => M._sim_peek(addr) >>> 0,
    // A live view of simulated RAM, or null where nothing is mapped.
    memory(addr, size) {
      const p = M._sim_memory(addr, size);
      return p ? new DataView(M.HEAPU8.buffer, p, size) : null;
    },
    send(text) { for (const c of text) M._sim_uart_send(c.charCodeAt(0)); },
    take: () => str(M._sim_uart_take()),
    symbol: name => M.ccall('sim_symbol', 'number', ['string'], [name]) >>> 0,
    variable: name => sim.peek(sim.symbol(name)),
    functionAt: addr => str(M._sim_function_at(addr)),
    functions: () => str(M._sim_functions()).trim().split('\n').map(l => {
      const i = l.indexOf(' ');
      return { addr: +l.slice(0, i), name: l.slice(i + 1) };
    }),
    disasm(addr) {
      const t = str(M._sim_disasm(addr)), i = t.indexOf(' ');
      return i < 0 ? null : { addr, size: +t.slice(0, i), text: t.slice(i + 1) };
    },
    breakpoint: (addr, on) => M._sim_breakpoint(addr, on ? 1 : 0),
  };
  if (base64) {
    const error = sim.loadBase64(base64);
    if (error) throw new Error(error);
  }
  return sim;
}
