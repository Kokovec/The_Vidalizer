<script lang="ts" generics="T">
  // A table that draws only the rows in view (fixed row height), with spacer rows for
  // the rest, so tens of thousands of rows scroll like a few. Cells must not wrap.
  import type { Snippet } from 'svelte';

  let {
    rows,
    key,
    head,
    row,
    rowHeight = 22,
  }: {
    rows: T[];
    key: (r: T) => string | number;
    head: Snippet;
    row: Snippet<[T, number]>; // the row and its index (for striping)
    rowHeight?: number;
  } = $props();

  const overscan = 8;
  let scrollTop = $state(0);
  let height = $state(400);

  const start = $derived(Math.max(0, Math.floor(scrollTop / rowHeight) - overscan));
  const end = $derived(Math.min(rows.length, Math.ceil((scrollTop + height) / rowHeight) + overscan));
  const visible = $derived(rows.slice(start, end));
</script>

<div class="scroll" bind:clientHeight={height} onscroll={(e) => (scrollTop = e.currentTarget.scrollTop)}>
  <table style="--row-h: {rowHeight}px">
    <thead>{@render head()}</thead>
    <tbody>
      {#if start > 0}<tr class="spacer" style="height: {start * rowHeight}px"><td></td></tr>{/if}
      {#each visible as r, i (key(r))}
        {@render row(r, start + i)}
      {/each}
      {#if end < rows.length}<tr class="spacer" style="height: {(rows.length - end) * rowHeight}px"><td></td></tr>{/if}
    </tbody>
  </table>
</div>

<style>
  .scroll {
    overflow: auto;
    min-height: 0;
    flex: 1;
  }

  table :global(tbody tr:not(.spacer)) {
    height: var(--row-h);
  }

  table :global(tbody tr:nth-child(even)) {
    background: none; /* striping by index instead: spacer rows shift nth-child */
  }

  table :global(tbody tr.alt) {
    background: var(--row-alt);
  }

  /* The column that takes the remaining width and ellipsizes (full text in its title). */
  table :global(td.fill) {
    width: 100%;
    max-width: 0;
    overflow: hidden;
    text-overflow: ellipsis;
  }

  .spacer td {
    padding: 0;
  }
</style>
