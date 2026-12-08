import { fireEvent, render, screen, waitFor } from '@testing-library/react';
import { afterEach, describe, expect, it, vi } from 'vitest';

import { CopyButton } from './CopyButton';

function stubClipboard(impl: () => Promise<void>) {
  Object.defineProperty(navigator, 'clipboard', {
    value: { writeText: vi.fn(impl) },
    configurable: true,
  });
  return navigator.clipboard.writeText as ReturnType<typeof vi.fn>;
}

afterEach(() => {
  Object.defineProperty(navigator, 'clipboard', {
    value: undefined,
    configurable: true,
  });
  vi.restoreAllMocks();
});

describe('<CopyButton>', () => {
  it('copies via the async clipboard API and shows transient feedback', async () => {
    const writeText = stubClipboard(() => Promise.resolve());
    render(<CopyButton text="secret-123" />);
    fireEvent.click(screen.getByRole('button', { name: 'Copy' }));
    await waitFor(() => expect(writeText).toHaveBeenCalledWith('secret-123'));
    expect(await screen.findByRole('button', { name: 'Copied' })).toBeInTheDocument();
  });

  it('honours a custom label', () => {
    render(<CopyButton text="ref" label="Copy reference" />);
    expect(screen.getByRole('button', { name: 'Copy reference' })).toBeInTheDocument();
  });

  it('stays un-copied when every copy path fails (fail quiet)', async () => {
    // jsdom has neither clipboard API nor execCommand — a rejecting
    // clipboard exercises the textarea fallback, which also fails here.
    stubClipboard(() => Promise.reject(new Error('denied')));
    render(<CopyButton text="x" />);
    fireEvent.click(screen.getByRole('button', { name: 'Copy' }));
    // Give the promise chain a tick; the label must not claim success.
    await new Promise((r) => setTimeout(r, 20));
    expect(screen.getByRole('button', { name: 'Copy' })).toBeInTheDocument();
    expect(screen.queryByRole('button', { name: 'Copied' })).not.toBeInTheDocument();
  });
});
