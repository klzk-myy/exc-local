/**
 * WebAuthnPanel — unsupported-browser gate, the register ceremony
 * (begin → navigator.credentials.create → finish), the authenticate
 * ceremony, cancellation, and the local passkey list.
 */
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { screen } from '@testing-library/react';
import userEvent from '@testing-library/user-event';

import { resetSessionForTests } from '@/lib/auth/session';
import { installFetchMock, renderApp, signInForTests } from '@/test/accountMocks';

import WebAuthnPanel from './WebAuthnPanel';

vi.mock('@/app/runtime', () => import('@/test/accountMocks').then((m) => m.runtimeModule()));

const STORE_KEY = 'exc.passkeys.v1';

function fakeCredential(id = 'cred-1') {
  return {
    id,
    rawId: new TextEncoder().encode(id).buffer,
    type: 'public-key',
    response: {
      clientDataJSON: new Uint8Array(8).buffer,
      attestationObject: new Uint8Array(8).buffer,
      authenticatorData: new Uint8Array(8).buffer,
      signature: new Uint8Array(8).buffer,
    },
  } as unknown as Credential;
}

function supportWebAuthn(create?: unknown, get?: unknown) {
  // Presence alone flips webauthnSupported() — any constructible works.
  Object.defineProperty(window, 'PublicKeyCredential', {
    value: Object,
    configurable: true,
    writable: true,
  });
  Object.defineProperty(navigator, 'credentials', {
    value: {
      create: create ?? vi.fn(() => Promise.resolve(fakeCredential())),
      get: get ?? vi.fn(() => Promise.resolve(fakeCredential('cred-auth'))),
    },
    configurable: true,
  });
}

beforeEach(() => {
  window.localStorage.clear();
  resetSessionForTests();
  signInForTests();
});

afterEach(() => {
  delete (window as { PublicKeyCredential?: unknown }).PublicKeyCredential;
  delete (navigator as { credentials?: unknown }).credentials;
});

describe('WebAuthnPanel', () => {
  it('renders the unsupported notice when PublicKeyCredential is absent', () => {
    renderApp(<WebAuthnPanel />);
    expect(screen.getByRole('status')).toHaveTextContent(/does not support WebAuthn/);
    expect(screen.queryByRole('button', { name: 'Register passkey' })).not.toBeInTheDocument();
  });

  it('runs the register ceremony and persists the local passkey label', async () => {
    supportWebAuthn();
    const calls = installFetchMock({
      'POST /api/v1/account/webauthn/register': {
        handler: (_url, init) => {
          const body = JSON.parse(init?.body as string) as { stage: string };
          return body.stage === 'begin'
            ? { body: { publicKey: { challenge: 'AQID', user: { id: 'dQ==', name: 'u' } } } }
            : { body: { status: 'registered' } };
        },
      },
    });
    renderApp(<WebAuthnPanel />);

    await userEvent.type(screen.getByLabelText('Passkey name'), 'YubiKey 5');
    await userEvent.click(screen.getByRole('button', { name: 'Register passkey' }));

    expect(await screen.findByText('Passkey registered.')).toBeInTheDocument();
    expect(screen.getByText('YubiKey 5')).toBeInTheDocument();
    // Both stages hit the same route; begin precedes finish.
    const posts = calls.filter((c) => c.url.includes('/account/webauthn/register'));
    expect(posts).toHaveLength(2);
    expect(JSON.parse(posts[0]?.init?.body as string)).toMatchObject({ stage: 'begin' });
    expect(JSON.parse(posts[1]?.init?.body as string)).toMatchObject({ stage: 'finish' });
    // Persisted for the next session.
    expect(JSON.parse(window.localStorage.getItem(STORE_KEY)!)).toEqual([
      expect.objectContaining({ credentialId: 'cred-1', name: 'YubiKey 5' }),
    ]);
  });

  it('defaults the label to "Passkey" and removes entries locally', async () => {
    supportWebAuthn();
    window.localStorage.setItem(
      STORE_KEY,
      JSON.stringify([
        { credentialId: 'old', name: 'Old key', registeredAt: '2026-01-01T00:00:00Z' },
      ]),
    );
    installFetchMock({ 'POST /api/v1/account/webauthn/register': { body: {} } });
    renderApp(<WebAuthnPanel />);

    expect(screen.getByText('Old key')).toBeInTheDocument();
    await userEvent.click(screen.getByRole('button', { name: 'Remove' }));
    expect(screen.queryByText('Old key')).not.toBeInTheDocument();
    expect(window.localStorage.getItem(STORE_KEY)).toBe('[]');

    // Register without a name → default label.
    await userEvent.click(screen.getByRole('button', { name: 'Register passkey' }));
    expect(await screen.findByText('Passkey registered.')).toBeInTheDocument();
    expect(screen.getByText('Passkey')).toBeInTheDocument();
  });

  it('runs the authenticate ceremony and surfaces FIDO2 elevation', async () => {
    supportWebAuthn();
    const calls = installFetchMock({
      'POST /api/v1/account/webauthn/authenticate': { body: { challenge: 'AQ==' } },
    });
    renderApp(<WebAuthnPanel />);

    await userEvent.click(screen.getByRole('button', { name: 'Verify with passkey' }));
    expect(
      await screen.findByText('Passkey verified — this session is now FIDO2-authenticated.'),
    ).toBeInTheDocument();
    const stages = calls
      .filter((c) => c.url.includes('/account/webauthn/authenticate'))
      .map((c) => (JSON.parse(c.init?.body as string) as { stage: string }).stage);
    expect(stages).toEqual(['begin', 'finish']);
  });

  it('surfaces a cancelled ceremony as an error, not a status', async () => {
    supportWebAuthn(vi.fn(() => Promise.resolve(null))); // user cancelled at the prompt
    installFetchMock({ 'POST /api/v1/account/webauthn/register': { body: {} } });
    renderApp(<WebAuthnPanel />);

    await userEvent.click(screen.getByRole('button', { name: 'Register passkey' }));
    expect(await screen.findByText(/passkey creation cancelled/)).toBeInTheDocument();
    // Nothing persisted on failure.
    expect(window.localStorage.getItem(STORE_KEY)).toBeNull();
  });
});
